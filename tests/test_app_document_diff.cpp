#include <cstdio>
#include <pthread.h>
#include <unistd.h>

#include "app/document_diff.h"
#include "base/string.h"
#include "test.h"
#include "text/line_hash.h"

// The oracle is recomputation. The model holds the two texts as plain bytes, cuts them into lines
// itself and knows nothing of pieces, change logs or hunks that are carried along. Its lines are
// those a diff counts (diff/diff.h): what a newline ends, and what follows the last newline when
// that is not empty.
struct ModelText {
    Array<uint8_t> bytes;
    Array<String> lines;       // contents without line terminators
    Array<uint64_t> hashes;    // of a last line without a newline: not the hash of its content
    bool has_unterminated_line;
    uint64_t document_line_count;   // as a document counts: one more than its newlines
};

constexpr uint64_t MODEL_TEXT_CAPACITY = 4ull << 20;
constexpr uint64_t MODEL_LINE_CAPACITY = 1ull << 18;

static void model_text_create(ModelText *text) {
    text->bytes = array_create<uint8_t>(MODEL_TEXT_CAPACITY);
    text->lines = array_create<String>(MODEL_LINE_CAPACITY);
    text->hashes = array_create<uint64_t>(MODEL_LINE_CAPACITY);
}

static void model_text_destroy(ModelText *text) {
    array_destroy(&text->bytes);
    array_destroy(&text->lines);
    array_destroy(&text->hashes);
}

static void model_text_split_lines(ModelText *text) {
    array_clear(&text->lines);
    array_clear(&text->hashes);
    uint64_t line_start = 0;
    text->document_line_count = 1;
    for (uint64_t offset = 0; offset < text->bytes.count; offset++) {
        if (text->bytes.items[offset] != '\n') continue;
        uint64_t content_end = offset;
        if (content_end > line_start && text->bytes.items[content_end - 1] == '\r') content_end -= 1;
        String *line = array_append(&text->lines);
        uint64_t *hash = array_append(&text->hashes);
        ASSERT(line != nullptr && hash != nullptr);
        *line = {text->bytes.items + line_start, content_end - line_start};
        *hash = line_hash(*line);
        line_start = offset + 1;
        text->document_line_count += 1;
    }
    text->has_unterminated_line = line_start < text->bytes.count;
    if (text->has_unterminated_line) {
        String *line = array_append(&text->lines);
        uint64_t *hash = array_append(&text->hashes);
        ASSERT(line != nullptr && hash != nullptr);
        *line = {text->bytes.items + line_start, text->bytes.count - line_start};
        *hash = ~line_hash(*line);
    }
}

// True for the last line of a text that does not end with a newline.
static bool model_line_is_unterminated(const ModelText *text, uint64_t line) {
    return text->has_unterminated_line && line + 1 == text->lines.count;
}

static void model_text_set(ModelText *text, String content) {
    array_clear(&text->bytes);
    uint8_t *bytes = array_append(&text->bytes, content.size);
    ASSERT(bytes != nullptr);
    if (content.size > 0) memcpy(bytes, content.data, content.size);
    model_text_split_lines(text);
}

static void model_text_read_document(ModelText *text, const Document *document) {
    array_clear(&text->bytes);
    uint8_t *bytes = array_append(&text->bytes, document->size);
    ASSERT(bytes != nullptr);
    document_read(document, 0, bytes, document->size);
    model_text_split_lines(text);
}

static String model_text_string(const ModelText *text) {
    return {text->bytes.items, text->bytes.count};
}

// The invariant, literally: the hunks ascend, do not touch, lie inside both texts, and every line
// outside them is the same text on both sides, with a newline on both or on neither.
static bool hunks_describe_difference(const DiffHunk *hunks, uint64_t hunk_count, const ModelText *base,
                                      const ModelText *document) {
    uint64_t base_line = 0;
    uint64_t document_line = 0;
    for (uint64_t index = 0; index <= hunk_count; index++) {
        DiffHunk hunk = {base->lines.count, 0, document->lines.count, 0};
        if (index < hunk_count) {
            hunk = hunks[index];
            if (hunk.base_line_count == 0 && hunk.document_line_count == 0) return false;
        }
        if (hunk.base_first_line < base_line || hunk.document_first_line < document_line) return false;
        uint64_t equal_line_count = hunk.base_first_line - base_line;
        if (equal_line_count != hunk.document_first_line - document_line) return false;
        if (index > 0 && index < hunk_count && equal_line_count == 0) return false;
        if (hunk.base_first_line > base->lines.count || hunk.base_line_count > base->lines.count - hunk.base_first_line)
            return false;
        if (hunk.document_first_line > document->lines.count ||
            hunk.document_line_count > document->lines.count - hunk.document_first_line) {
            return false;
        }
        for (uint64_t line = 0; line < equal_line_count; line++) {
            if (!string_equals(base->lines.items[base_line + line], document->lines.items[document_line + line]))
                return false;
            if (model_line_is_unterminated(base, base_line + line) !=
                model_line_is_unterminated(document, document_line + line))
                return false;
        }
        base_line = hunk.base_first_line + hunk.base_line_count;
        document_line = hunk.document_first_line + hunk.document_line_count;
    }
    return true;
}

static bool hunks_are_equal(const DiffHunk *first, uint64_t first_count, const DiffHunk *second, uint64_t second_count) {
    if (first_count != second_count) return false;
    return first_count == 0 || memcmp(first, second, first_count * sizeof(DiffHunk)) == 0;
}

// What diff_lines gives for the two whole texts.
static void model_diff(const ModelText *base, const ModelText *document, Arena *scratch, Array<DiffHunk> *hunks) {
    array_clear(hunks);
    bool is_exact = diff_lines(base->hashes.items, base->hashes.count, document->hashes.items, document->hashes.count,
                               UINT64_MAX, scratch, hunks, nullptr);
    ASSERT(is_exact);
}

static bool touched_ranges_are_valid(const DocumentDiff *diff, uint64_t line_count) {
    if (diff->touched_range_count > DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT) return false;
    uint64_t end_line = 0;
    for (uint32_t index = 0; index < diff->touched_range_count; index++) {
        DocumentLineRange range = diff->touched_ranges[index];
        if (range.line_count == 0) return false;
        if (index > 0 && range.first_line <= end_line) return false;
        if (range.first_line > line_count || range.line_count > line_count - range.first_line) return false;
        end_line = range.first_line + range.line_count;
    }
    return true;
}

// What the header says a hunk costs a refine call, from the texts of the model.
static uint64_t model_refine_cost(const ModelText *base, const ModelText *document, DiffHunk hunk) {
    uint64_t cost = hunk.base_line_count + hunk.document_line_count;
    if (hunk.base_line_count == 0 || hunk.document_line_count == 0) return cost;
    if (hunk.base_line_count > DOCUMENT_DIFF_REFINE_LINE_LIMIT || hunk.document_line_count > DOCUMENT_DIFF_REFINE_LINE_LIMIT)
        return cost;
    const ModelText *texts[2] = {base, document};
    uint64_t first_lines[2] = {hunk.base_first_line, hunk.document_first_line};
    uint64_t line_counts[2] = {hunk.base_line_count, hunk.document_line_count};
    uint64_t sizes[2];
    for (uint32_t side = 0; side < 2; side++) {
        const String *lines = texts[side]->lines.items;
        uint64_t end_line = first_lines[side] + line_counts[side];
        const uint8_t *end =
            end_line < texts[side]->lines.count ? lines[end_line].data : texts[side]->bytes.items + texts[side]->bytes.count;
        sizes[side] = (uint64_t)(end - lines[first_lines[side]].data);
        if (sizes[side] > DOCUMENT_DIFF_REFINE_SIZE_LIMIT) return cost;
    }
    cost += sizes[1] / DOCUMENT_DIFF_REFINE_SIZE_PER_LINE;
    cost += minimum(hunk.base_line_count * hunk.document_line_count, DOCUMENT_DIFF_REFINE_WORK_LIMIT) /
            DOCUMENT_DIFF_REFINE_WORK_PER_LINE;
    return cost;
}

// What a refine call with `line_limit` does, as the header says: `is_looked` gets one flag per
// hunk the call looks at, and `ranges` become the touched ranges it leaves.
static void model_refine_plan(const ModelText *base, const ModelText *document, const DiffHunk *hunks, uint64_t hunk_count,
                              uint64_t line_limit, uint8_t *is_looked, DocumentLineRange *ranges, uint32_t *range_count) {
    uint64_t cost = 0;
    uint64_t hunk_index = 0;
    uint32_t first_range = 0;
    while (first_range < *range_count && cost < line_limit) {
        DocumentLineRange *range = &ranges[first_range];
        while (hunk_index < hunk_count &&
               hunks[hunk_index].document_first_line + hunks[hunk_index].document_line_count <= range->first_line) {
            hunk_index += 1;
        }
        if (hunk_index == hunk_count || hunks[hunk_index].document_first_line >= range->first_line + range->line_count) {
            first_range += 1;
            continue;
        }
        is_looked[hunk_index] = 1;
        cost += model_refine_cost(base, document, hunks[hunk_index]);
        uint64_t end_line = hunks[hunk_index].document_first_line + hunks[hunk_index].document_line_count;
        while (first_range < *range_count && ranges[first_range].first_line + ranges[first_range].line_count <= end_line)
            first_range += 1;
        if (first_range < *range_count && ranges[first_range].first_line < end_line) {
            ranges[first_range].line_count -= end_line - ranges[first_range].first_line;
            ranges[first_range].first_line = end_line;
        }
    }
    *range_count -= first_range;
    memmove(ranges, ranges + first_range, *range_count * sizeof(DocumentLineRange));
}

// Random text of short lines from a small vocabulary, so that equal lines are common, with both
// line terminators and empty lines.
static void text_append_random_lines(Array<uint8_t> *bytes, uint64_t line_count, uint64_t vocabulary_size,
                                     uint64_t *random_state) {
    for (uint64_t line = 0; line < line_count; line++) {
        uint64_t word = random_next(random_state) % (vocabulary_size + 1);
        if (word > 0) {
            char content[32];
            int32_t size = snprintf(content, sizeof(content), "line %llu", (unsigned long long)word);
            uint8_t *copy = array_append(bytes, (uint64_t)size);
            ASSERT(copy != nullptr);
            memcpy(copy, content, (uint64_t)size);
        }
        if (random_next(random_state) % 8 == 0) *array_append(bytes) = '\r';
        *array_append(bytes) = '\n';
    }
}

static bool is_all_zero(const void *memory, uint64_t size) {
    const uint8_t *bytes = (const uint8_t *)memory;
    for (uint64_t index = 0; index < size; index++) {
        if (bytes[index] != 0) return false;
    }
    return true;
}

static void test_base_create() {
    ModelText model = {};
    model_text_create(&model);
    uint64_t random_state = 11;
    for (uint64_t round = 0; round < 50; round++) {
        array_clear(&model.bytes);
        text_append_random_lines(&model.bytes, random_next(&random_state) % 60, 5, &random_state);
        if (round % 3 == 0 && model.bytes.count > 0) model.bytes.count -= 1;
        if (round % 7 == 0) *array_append(&model.bytes) = '\r';
        model_text_split_lines(&model);

        DiffBase base;
        JobControl control = {};
        CHECK(diff_base_create(&base, model_text_string(&model), &control) == DiffBaseResult::Ok);
        CHECK(control.done_size.load() == control.total_size.load());
        CHECK(base.document.size == model.bytes.count);
        CHECK(base.hashes.count == model.lines.count && document_line_count(&base.document) == model.document_line_count);
        CHECK(document_diffed_line_count(&base.document) == model.lines.count);
        bool is_equal = base.hashes.count == model.hashes.count;
        for (uint64_t line = 0; is_equal && line < model.hashes.count; line++) {
            is_equal = base.hashes.items[line] == model.hashes.items[line];
        }
        CHECK(is_equal);
        diff_base_destroy(&base);
        CHECK(is_all_zero(&base, sizeof(base)));
        diff_base_destroy(&base);
        CHECK(is_all_zero(&base, sizeof(base)));
    }

    DiffBase empty_base;
    CHECK(diff_base_create(&empty_base, String{}, nullptr) == DiffBaseResult::Ok);
    CHECK(empty_base.hashes.count == 0 && document_diffed_line_count(&empty_base.document) == 0);
    diff_base_destroy(&empty_base);
    model_text_destroy(&model);
}

static void test_create_and_destroy() {
    DocumentDiff diff;
    memset(&diff, 0xff, sizeof(diff));
    document_diff_create(&diff);
    CHECK(diff.hunks.capacity == DOCUMENT_DIFF_HUNK_LIMIT && diff.hunks.count == 0);
    CHECK(diff.base_kind == DiffBaseKind::None && !diff.has_hunks && !diff.needs_compute);
    CHECK(diff.touched_range_count == 0 && diff.followed_change_sequence == 0);
    document_diff_destroy(&diff);
    CHECK(is_all_zero(&diff, sizeof(diff)));
    document_diff_destroy(&diff);
    CHECK(is_all_zero(&diff, sizeof(diff)));

    document_diff_create_with_hunk_capacity(&diff, 0);
    CHECK(diff.hunks.capacity == 1);
    document_diff_destroy(&diff);
}

static void test_set_base() {
    ModelText text = {};
    model_text_create(&text);
    uint64_t random_state = 3;
    text_append_random_lines(&text.bytes, 20, 5, &random_state);
    Document document;
    CHECK(document_create(&document, model_text_string(&text), 100, nullptr));
    DocumentDiff diff;
    document_diff_create(&diff);

    uint64_t generation = diff.hunks_generation;
    document_diff_set_base(&diff, &document, DiffBaseKind::Present, UINT64_MAX);
    CHECK(diff.base_kind == DiffBaseKind::Present && !diff.has_hunks && diff.needs_compute && diff.hunks.count == 0);
    CHECK(diff.followed_change_sequence == 100 && diff.touched_range_count == 0);
    CHECK(diff.hunks_generation > generation);

    generation = diff.hunks_generation;
    document_diff_set_base(&diff, &document, DiffBaseKind::Absent, 0);
    CHECK(diff.base_kind == DiffBaseKind::Absent && diff.has_hunks && !diff.needs_compute && diff.hunks.count == 1);
    CHECK(diff.hunks.items[0].base_first_line == 0 && diff.hunks.items[0].base_line_count == 0);
    CHECK(diff.hunks.items[0].document_first_line == 0 && diff.hunks.items[0].document_line_count == 20);
    CHECK(diff.hunks_generation > generation);

    generation = diff.hunks_generation;
    document_diff_set_base(&diff, &document, DiffBaseKind::None, 0);
    CHECK(diff.base_kind == DiffBaseKind::None && !diff.has_hunks && !diff.needs_compute && diff.hunks.count == 0);
    CHECK(diff.hunks_generation > generation);

    document_diff_destroy(&diff);
    document_destroy(&document);
    model_text_destroy(&text);
}

// The one hunk of an Absent base has room for any document. Where its append is refused all the
// same (memory_test_start), there are no hunks, and the next follow puts the hunk.
static void test_absent_base_refused_hunk() {
    ModelText text = {};
    model_text_create(&text);
    uint64_t random_state = 5;
    text_append_random_lines(&text.bytes, 20, 5, &random_state);
    Document document;
    CHECK(document_create(&document, model_text_string(&text), 100, nullptr));
    DocumentDiff diff;
    document_diff_create(&diff);
    const void *containers[1] = {&diff.hunks};
    MemoryTest refusal = {};
    refusal.containers = containers;
    refusal.container_count = 1;
    refusal.own.refused_count = 1;

    memory_test_start(&refusal);
    document_diff_set_base(&diff, &document, DiffBaseKind::Absent, 0);
    memory_test_stop();
    CHECK(diff.base_kind == DiffBaseKind::Absent && !diff.has_hunks && diff.hunks.count == 0);
    uint64_t generation = diff.hunks_generation;
    document_diff_follow(&diff, &document);
    CHECK(diff.has_hunks && diff.hunks.count == 1 && diff.hunks.items[0].document_line_count == 20);
    CHECK(diff.hunks_generation > generation);

    DocumentEdit edit = {0, 0, string_literal("first\n")};
    CHECK(document_apply_edits(&document, &edit, 1, document.change_sequence));
    memory_test_start(&refusal);
    document_diff_follow(&diff, &document);
    memory_test_stop();
    CHECK(!diff.has_hunks && diff.hunks.count == 0 && diff.followed_change_sequence == document.change_sequence);
    document_diff_follow(&diff, &document);
    CHECK(diff.has_hunks && diff.hunks.count == 1);
    CHECK(diff.hunks.items[0].base_line_count == 0 && diff.hunks.items[0].document_first_line == 0);
    CHECK(diff.hunks.items[0].document_line_count == 21);

    // A follow that has nothing to follow and nothing to put leaves the hunks alone.
    generation = diff.hunks_generation;
    document_diff_follow(&diff, &document);
    CHECK(diff.hunks_generation == generation && diff.hunks.count == 1);

    document_diff_destroy(&diff);
    document_destroy(&document);
    model_text_destroy(&text);
}

// Two random texts that share most of their lines.
static void model_fill_related_texts(ModelText *base, ModelText *document, uint64_t line_limit, uint64_t *random_state) {
    array_clear(&base->bytes);
    array_clear(&document->bytes);
    uint64_t vocabulary_size = 2 + random_next(random_state) % 30;
    uint64_t run_count = random_next(random_state) % 12;
    for (uint64_t run = 0; run < run_count; run++) {
        uint64_t line_count = random_next(random_state) % (line_limit / 8 + 1);
        uint64_t kind = random_next(random_state) % 4;
        if (kind == 0) {
            text_append_random_lines(&base->bytes, line_count, vocabulary_size, random_state);
        } else if (kind == 1) {
            text_append_random_lines(&document->bytes, line_count, vocabulary_size, random_state);
        } else {
            uint64_t start_offset = base->bytes.count;
            text_append_random_lines(&base->bytes, line_count, vocabulary_size, random_state);
            uint64_t size = base->bytes.count - start_offset;
            uint8_t *copy = array_append(&document->bytes, size);
            ASSERT(copy != nullptr);
            if (size > 0) memcpy(copy, base->bytes.items + start_offset, size);
        }
    }
    if (random_next(random_state) % 2 == 0 && base->bytes.count > 0) base->bytes.count -= 1;
    if (random_next(random_state) % 2 == 0 && document->bytes.count > 0) document->bytes.count -= 1;
    model_text_split_lines(base);
    model_text_split_lines(document);
}

static void test_compute_and_set_hunks() {
    ModelText base_text = {};
    ModelText document_text = {};
    model_text_create(&base_text);
    model_text_create(&document_text);
    Array<DiffHunk> computed_hunks = array_create<DiffHunk>(MODEL_LINE_CAPACITY);
    Array<DiffHunk> expected_hunks = array_create<DiffHunk>(MODEL_LINE_CAPACITY);
    Arena arena = arena_create(64ull << 20);
    DocumentDiff diff;
    document_diff_create(&diff);

    uint64_t seed_count = memory_is_guarded() ? 150 : 300;
    for (uint64_t seed = 1; seed <= seed_count; seed++) {
        uint64_t random_state = seed;
        model_fill_related_texts(&base_text, &document_text, 200, &random_state);
        DiffBase base;
        Document document;
        CHECK(diff_base_create(&base, model_text_string(&base_text), nullptr) == DiffBaseResult::Ok);
        CHECK(document_create(&document, model_text_string(&document_text), seed, nullptr));
        document_diff_set_base(&diff, &document, DiffBaseKind::Present, base.hashes.count);

        DocumentSnapshot snapshot;
        CHECK(document_snapshot_create(&snapshot, &document, &arena));
        array_clear(&computed_hunks);
        JobControl control = {};
        DocumentDiffResult result = document_diff_compute(&snapshot, &base, UINT64_MAX, &computed_hunks, &control);
        CHECK(result == DocumentDiffResult::Ok);
        CHECK(control.done_size.load() == control.total_size.load());
        model_diff(&base_text, &document_text, &arena, &expected_hunks);

        uint64_t generation = diff.hunks_generation;
        diff.needs_compute = false;
        bool is_installed =
            document_diff_set_hunks(&diff, &document, computed_hunks.items, computed_hunks.count, snapshot.change_sequence);
        bool is_right = is_installed && diff.has_hunks && !diff.needs_compute && diff.touched_range_count == 0 &&
                        diff.hunks_generation > generation && diff.followed_change_sequence == document.change_sequence &&
                        hunks_describe_difference(diff.hunks.items, diff.hunks.count, &base_text, &document_text) &&
                        hunks_are_equal(diff.hunks.items, diff.hunks.count, expected_hunks.items, expected_hunks.count);
        CHECK(is_right);
        if (!is_right) printf("test_compute_and_set_hunks: seed %llu\n", (unsigned long long)seed);

        arena_rewind(&arena, 0);
        document_destroy(&document);
        diff_base_destroy(&base);
    }

    document_diff_destroy(&diff);
    arena_destroy(&arena);
    array_destroy(&computed_hunks);
    array_destroy(&expected_hunks);
    model_text_destroy(&base_text);
    model_text_destroy(&document_text);
}

// How often the random operations reached the states that matter, printed with the results.
struct DiffTestCoverage {
    uint64_t followed_change_count;
    uint64_t follow_without_log_count;
    uint64_t follow_into_full_hunks_count;
    uint64_t refined_call_count;
    uint64_t refine_changing_call_count;
    uint64_t refine_into_full_hunks_count;
    uint64_t refine_beyond_limits_count;
    uint64_t coarse_compute_count;
    uint64_t too_many_hunks_compute_count;
    uint64_t installed_count;
    uint64_t installed_with_changes_count;
    uint64_t refused_install_count;
    uint64_t exact_state_count;
    uint64_t hunk_count_maximum;
    uint64_t full_touched_ranges_count;
};

// One document with its base and its diff, driven through random operations. After every
// operation the state is checked against what the model recomputes from the two texts.
struct DiffTest {
    uint64_t seed;
    uint64_t round;
    uint64_t random_state;
    uint64_t failure_count;
    DiffTestCoverage coverage;

    ModelText base_text;
    ModelText original_text;   // what the document was created from
    ModelText followed_text;   // the document at diff.followed_change_sequence
    ModelText snapshot_text;   // the document when `snapshot` was made
    DiffBase base;
    Document document;
    DocumentDiff diff;
    uint64_t hunk_capacity;

    // The touched lines as the header describes them, one flag per line of followed_text.
    Array<uint8_t> touched_flags;
    bool expected_needs_compute;

    Arena snapshot_arena;
    DocumentSnapshot snapshot;
    bool has_snapshot;
    Array<DiffHunk> computed_hunks;
    uint64_t computed_change_sequence;
    bool has_computed_hunks;
    bool is_computed_exact;
    // 0: none, 1: an undo is unfinished, 2: a redo is unfinished
    uint32_t unfinished_kind;
    uint64_t unfinished_edit_limit;

    Array<DiffHunk> previous_hunks;
    Array<DiffHunk> expected_hunks;
    Array<uint8_t> edit_bytes;
    Arena scratch;
};

constexpr uint64_t TEST_HUNK_CAPACITY = 1 << 12;

static void diff_test_create(DiffTest *test) {
    *test = {};
    model_text_create(&test->base_text);
    model_text_create(&test->original_text);
    model_text_create(&test->followed_text);
    model_text_create(&test->snapshot_text);
    test->touched_flags = array_create<uint8_t>(MODEL_LINE_CAPACITY);
    test->snapshot_arena = arena_create(16ull << 20);
    test->computed_hunks = array_create<DiffHunk>(TEST_HUNK_CAPACITY);
    test->previous_hunks = array_create<DiffHunk>(TEST_HUNK_CAPACITY);
    test->expected_hunks = array_create<DiffHunk>(MODEL_LINE_CAPACITY);
    test->edit_bytes = array_create<uint8_t>(1 << 16);
    test->scratch = arena_create(64ull << 20);
}

static void diff_test_destroy(DiffTest *test) {
    model_text_destroy(&test->base_text);
    model_text_destroy(&test->original_text);
    model_text_destroy(&test->followed_text);
    model_text_destroy(&test->snapshot_text);
    array_destroy(&test->touched_flags);
    arena_destroy(&test->snapshot_arena);
    array_destroy(&test->computed_hunks);
    array_destroy(&test->previous_hunks);
    array_destroy(&test->expected_hunks);
    array_destroy(&test->edit_bytes);
    arena_destroy(&test->scratch);
}

static void diff_test_fail(DiffTest *test, const char *what) {
    test->failure_count += 1;
    CHECK(false);
    if (test->failure_count <= 3) {
        printf("document diff: %s: seed %llu round %llu\n", what, (unsigned long long)test->seed,
               (unsigned long long)test->round);
    }
}

static void diff_test_expect(DiffTest *test, bool condition, const char *what) {
    test_check_count += 1;
    if (!condition) diff_test_fail(test, what);
}

// Opens a document and a base for one seed. `hunk_capacity` is the room of every hunks array.
static void diff_test_open(DiffTest *test, uint64_t seed, uint64_t line_limit, uint64_t hunk_capacity,
                           DiffBaseKind base_kind) {
    test->seed = seed;
    test->round = 0;
    test->random_state = seed;
    test->hunk_capacity = hunk_capacity;
    model_fill_related_texts(&test->base_text, &test->original_text, line_limit, &test->random_state);
    ASSERT(diff_base_create(&test->base, model_text_string(&test->base_text), nullptr) == DiffBaseResult::Ok);
    ASSERT(document_create(&test->document, model_text_string(&test->original_text), seed * 1000, nullptr));
    document_diff_create_with_hunk_capacity(&test->diff, hunk_capacity);
    document_diff_set_base(&test->diff, &test->document, base_kind, test->base.hashes.count);
    test->expected_needs_compute = base_kind == DiffBaseKind::Present;
    model_text_read_document(&test->followed_text, &test->document);
    array_clear(&test->touched_flags);
    array_clear(&test->previous_hunks);
    test->has_snapshot = false;
    test->has_computed_hunks = false;
    test->unfinished_kind = 0;
    arena_rewind(&test->snapshot_arena, 0);
}

static void diff_test_close(DiffTest *test) {
    document_diff_destroy(&test->diff);
    document_destroy(&test->document);
    diff_base_destroy(&test->base);
}

static void touched_flags_apply_change(Array<uint8_t> *flags, const DocumentChange *change) {
    array_remove(flags, change->first_line, change->removed_newline_count + 1);
    uint8_t *inserted = array_insert(flags, change->first_line, change->inserted_newline_count + 1);
    ASSERT(inserted != nullptr);
    memset(inserted, 1, change->inserted_newline_count + 1);

    for (;;) {
        uint64_t run_count = 0;
        uint64_t nearest_start = 0;
        uint64_t nearest_size = UINT64_MAX;
        uint64_t gap_start = INVALID_LINE;
        for (uint64_t line = 0; line < flags->count; line++) {
            bool is_run_start = flags->items[line] != 0 && (line == 0 || flags->items[line - 1] == 0);
            if (is_run_start) {
                run_count += 1;
                if (gap_start != INVALID_LINE && line - gap_start < nearest_size) {
                    nearest_start = gap_start;
                    nearest_size = line - gap_start;
                }
            }
            if (flags->items[line] == 0 && line > 0 && flags->items[line - 1] != 0) gap_start = line;
        }
        if (run_count <= DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT) break;
        memset(flags->items + nearest_start, 1, nearest_size);
    }
}

static bool touched_flags_equal_ranges(const Array<uint8_t> *flags, const DocumentDiff *diff) {
    uint32_t range_index = 0;
    uint64_t line = 0;
    while (line < flags->count) {
        if (flags->items[line] == 0) {
            line += 1;
            continue;
        }
        uint64_t end_line = line;
        while (end_line < flags->count && flags->items[end_line] != 0) end_line += 1;
        if (range_index == diff->touched_range_count) return false;
        DocumentLineRange range = diff->touched_ranges[range_index++];
        if (range.first_line != line || range.line_count != end_line - line) return false;
        line = end_line;
    }
    return range_index == diff->touched_range_count;
}

static void touched_flags_set_from_ranges(Array<uint8_t> *flags, const DocumentDiff *diff, uint64_t line_count) {
    array_clear(flags);
    uint8_t *items = array_append(flags, line_count);
    ASSERT(items != nullptr);
    for (uint32_t index = 0; index < diff->touched_range_count; index++) {
        memset(items + diff->touched_ranges[index].first_line, 1, diff->touched_ranges[index].line_count);
    }
}

// Checks everything that must hold between two operations, whatever they were.
static void diff_test_check(DiffTest *test, uint64_t generation_before) {
    const DocumentDiff *diff = &test->diff;
    if (diff->followed_change_sequence == test->document.change_sequence) {
        model_text_read_document(&test->followed_text, &test->document);
    }
    diff_test_expect(test, diff->needs_compute == test->expected_needs_compute, "needs_compute");
    diff_test_expect(test, diff->hunks.capacity == test->hunk_capacity && diff->staged_hunks.capacity == test->hunk_capacity,
                     "capacities");
    diff_test_expect(test, diff->staged_hunks.count == 0 && diff->refine_hashes.count == 0 && diff->refine_hunks.count == 0,
                     "scratch arrays are empty");
    if (diff->base_kind == DiffBaseKind::None) {
        diff_test_expect(test, !diff->has_hunks && diff->hunks.count == 0 && diff->touched_range_count == 0, "no base");
    } else if (diff->base_kind == DiffBaseKind::Absent) {
        DiffHunk whole = {0, 0, 0, test->followed_text.lines.count};
        diff_test_expect(test,
                         diff->has_hunks && hunks_are_equal(diff->hunks.items, diff->hunks.count, &whole,
                                                            whole.document_line_count > 0 ? 1 : 0),
                         "absent base");
        diff_test_expect(test, diff->touched_range_count == 0, "absent base touched ranges");
    } else if (diff->has_hunks) {
        diff_test_expect(
            test, hunks_describe_difference(diff->hunks.items, diff->hunks.count, &test->base_text, &test->followed_text),
            "hunks describe the difference");
        diff_test_expect(test, touched_ranges_are_valid(diff, test->followed_text.document_line_count),
                         "touched ranges are valid");
        diff_test_expect(test, touched_flags_equal_ranges(&test->touched_flags, diff),
                         "touched ranges are those of the model");
    } else {
        diff_test_expect(test, diff->hunks.count == 0 && diff->touched_range_count == 0, "dropped hunks");
    }

    bool is_changed =
        !hunks_are_equal(diff->hunks.items, diff->hunks.count, test->previous_hunks.items, test->previous_hunks.count);
    diff_test_expect(test, diff->hunks_generation >= generation_before, "generation never decreases");
    if (is_changed) diff_test_expect(test, diff->hunks_generation > generation_before, "generation follows the hunks");
    test->coverage.hunk_count_maximum = maximum(test->coverage.hunk_count_maximum, diff->hunks.count);
    if (diff->touched_range_count == DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT) test->coverage.full_touched_ranges_count += 1;
    array_clear(&test->previous_hunks);
    DiffHunk *copy = array_append(&test->previous_hunks, diff->hunks.count);
    ASSERT(copy != nullptr);
    if (diff->hunks.count > 0) memcpy(copy, diff->hunks.items, diff->hunks.count * sizeof(DiffHunk));
}

// What is left of the last hunk when the empty last lines of the two texts, which
// diff_hunks_apply_change knows nothing of, are no lines: `base_line_count` and
// `document_line_count` are the lines a diff counts.
static void model_keep_diffed_lines(Array<DiffHunk> *hunks, uint64_t base_line_count, uint64_t document_line_count) {
    if (hunks->count == 0) return;
    DiffHunk *hunk = &hunks->items[hunks->count - 1];
    uint64_t base_end_line = minimum(hunk->base_first_line + hunk->base_line_count, base_line_count);
    uint64_t document_end_line = minimum(hunk->document_first_line + hunk->document_line_count, document_line_count);
    hunk->base_first_line = minimum(hunk->base_first_line, base_end_line);
    hunk->document_first_line = minimum(hunk->document_first_line, document_end_line);
    hunk->base_line_count = base_end_line - hunk->base_first_line;
    hunk->document_line_count = document_end_line - hunk->document_first_line;
    if (hunk->base_line_count == 0 && hunk->document_line_count == 0) hunks->count -= 1;
}

// Carries `hunks` and the touched flags across changes one at a time, to `document` as it is after
// them. Returns false when the hunks do not fit into `hunk_capacity`.
static bool model_follow_changes(Array<DiffHunk> *hunks, uint64_t hunk_capacity, Array<uint8_t> *touched_flags,
                                 const DocumentChange *changes, uint64_t change_count, uint64_t base_line_count,
                                 const Document *document) {
    uint64_t capacity = hunks->capacity;
    hunks->capacity = hunk_capacity;
    bool is_applied = true;
    for (uint64_t index = 0; is_applied && index < change_count; index++) {
        is_applied = diff_hunks_apply_change(hunks, changes[index].first_line, changes[index].removed_newline_count,
                                             changes[index].inserted_newline_count);
        if (is_applied) touched_flags_apply_change(touched_flags, &changes[index]);
    }
    hunks->capacity = capacity;
    if (is_applied && change_count > 0) {
        uint64_t diffed_line_count = document_diffed_line_count(document);
        model_keep_diffed_lines(hunks, base_line_count, diffed_line_count);
        // A touched empty last line is in no hunk: the line in front of it is touched instead.
        if (diffed_line_count < touched_flags->count && touched_flags->items[diffed_line_count] != 0) {
            touched_flags->items[diffed_line_count] = 0;
            if (diffed_line_count > 0) touched_flags->items[diffed_line_count - 1] = 1;
        }
    }
    return is_applied;
}

static void expected_hunks_set(DiffTest *test, const DiffHunk *hunks, uint64_t hunk_count) {
    array_clear(&test->expected_hunks);
    DiffHunk *copy = array_append(&test->expected_hunks, hunk_count);
    ASSERT(copy != nullptr);
    if (hunk_count > 0) memcpy(copy, hunks, hunk_count * sizeof(DiffHunk));
}

static void diff_test_follow(DiffTest *test) {
    DocumentDiff *diff = &test->diff;
    const DocumentChange *changes;
    uint64_t change_count;
    bool is_in_log = document_changes_since(&test->document, diff->followed_change_sequence, &changes, &change_count);
    bool is_behind = diff->followed_change_sequence != test->document.change_sequence;
    bool had_hunks = diff->base_kind == DiffBaseKind::Present && diff->has_hunks;
    bool is_applied = false;
    if (had_hunks) {
        expected_hunks_set(test, diff->hunks.items, diff->hunks.count);
        is_applied = is_in_log && model_follow_changes(&test->expected_hunks, test->hunk_capacity, &test->touched_flags,
                                                       changes, change_count, test->base.hashes.count, &test->document);
    }

    document_diff_follow(diff, &test->document);
    diff_test_expect(test, diff->followed_change_sequence == test->document.change_sequence, "follow catches up");
    if (diff->base_kind == DiffBaseKind::Present && is_behind) test->expected_needs_compute = true;
    if (had_hunks) {
        if (is_applied) test->coverage.followed_change_count += change_count;
        if (!is_in_log) test->coverage.follow_without_log_count += 1;
        if (is_in_log && !is_applied) test->coverage.follow_into_full_hunks_count += 1;
        diff_test_expect(test, diff->has_hunks == is_applied, "follow keeps or drops the hunks");
        if (is_applied) {
            diff_test_expect(test,
                             hunks_are_equal(diff->hunks.items, diff->hunks.count, test->expected_hunks.items,
                                             test->expected_hunks.count),
                             "follow equals change by change");
        }
    }
}

static void diff_test_refine(DiffTest *test, uint64_t line_limit) {
    DocumentDiff *diff = &test->diff;
    uint64_t scratch_used_size = test->scratch.used_size;
    uint64_t old_hunk_count = diff->hunks.count;
    DiffHunk *old_hunks = arena_allocate_array<DiffHunk>(&test->scratch, old_hunk_count + 1);
    ASSERT(old_hunks != nullptr);
    if (old_hunk_count > 0) memcpy(old_hunks, diff->hunks.items, old_hunk_count * sizeof(DiffHunk));
    DocumentLineRange old_ranges[DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT];
    uint32_t old_range_count = diff->touched_range_count;
    memcpy(old_ranges, diff->touched_ranges, sizeof(old_ranges));
    bool is_caught_up = diff->followed_change_sequence == test->document.change_sequence;
    bool is_refinable = diff->base_kind == DiffBaseKind::Present && diff->has_hunks && is_caught_up;
    uint8_t *is_looked = arena_allocate(&test->scratch, old_hunk_count + 1, 1);
    ASSERT(is_looked != nullptr);
    DocumentLineRange expected_ranges[DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT];
    uint32_t expected_range_count = old_range_count;
    memcpy(expected_ranges, old_ranges, sizeof(old_ranges));
    if (is_refinable) {
        model_text_read_document(&test->followed_text, &test->document);
        model_refine_plan(&test->base_text, &test->followed_text, old_hunks, old_hunk_count, line_limit, is_looked,
                          expected_ranges, &expected_range_count);
    }

    uint64_t arena_used_size = test->scratch.used_size;
    bool is_left = document_diff_refine(diff, &test->document, &test->base, line_limit, &test->scratch);
    diff_test_expect(test, test->scratch.used_size == arena_used_size, "refine rewinds its scratch");
    diff_test_expect(test, is_left == (diff->touched_range_count > 0), "refine reports what is left");

    if (!is_refinable || line_limit == 0) {
        diff_test_expect(test, hunks_are_equal(diff->hunks.items, diff->hunks.count, old_hunks, old_hunk_count),
                         "refine without anything to do leaves the hunks");
        diff_test_expect(test,
                         diff->touched_range_count == old_range_count &&
                             memcmp(diff->touched_ranges, old_ranges, old_range_count * sizeof(DocumentLineRange)) == 0,
                         "refine without anything to do leaves the touched ranges");
        arena_rewind(&test->scratch, scratch_used_size);
        return;
    }

    diff_test_expect(test,
                     diff->touched_range_count == expected_range_count &&
                         memcmp(diff->touched_ranges, expected_ranges, expected_range_count * sizeof(DocumentLineRange)) ==
                             0,
                     "refine leaves the touched ranges behind the hunks that line_limit covers");
    if (old_range_count > 0) {
        diff_test_expect(test,
                         diff->touched_range_count < old_range_count ||
                             diff->touched_ranges[0].first_line > old_ranges[0].first_line,
                         "refine makes progress");
    }

    if (old_range_count > 0) test->coverage.refined_call_count += 1;
    if (!hunks_are_equal(diff->hunks.items, diff->hunks.count, old_hunks, old_hunk_count)) {
        test->coverage.refine_changing_call_count += 1;
    }
    // Every hunk with lines on both sides that the call has looked at is now what diff_lines finds
    // inside it; every other hunk is as it was.
    uint64_t new_index = 0;
    bool is_right = true;
    for (uint64_t old_index = 0; is_right && old_index < old_hunk_count; old_index++) {
        DiffHunk old_hunk = old_hunks[old_index];
        array_clear(&test->expected_hunks);
        bool is_beyond_limits = old_hunk.base_line_count > DOCUMENT_DIFF_REFINE_LINE_LIMIT ||
                                old_hunk.document_line_count > DOCUMENT_DIFF_REFINE_LINE_LIMIT;
        if (is_looked[old_index] == 0 || old_hunk.base_line_count == 0 || old_hunk.document_line_count == 0) {
            *array_append(&test->expected_hunks) = old_hunk;
        } else if (is_beyond_limits) {
            *array_append(&test->expected_hunks) = old_hunk;
            test->expected_needs_compute = true;
            test->coverage.refine_beyond_limits_count += 1;
        } else {
            bool is_exact =
                diff_lines(test->base_text.hashes.items + old_hunk.base_first_line, old_hunk.base_line_count,
                           test->followed_text.hashes.items + old_hunk.document_first_line, old_hunk.document_line_count,
                           DOCUMENT_DIFF_REFINE_WORK_LIMIT, &test->scratch, &test->expected_hunks, nullptr);
            if (!is_exact) {
                test->expected_needs_compute = true;
                test->coverage.refine_beyond_limits_count += 1;
            }
            for (uint64_t index = 0; index < test->expected_hunks.count; index++) {
                test->expected_hunks.items[index].base_first_line += old_hunk.base_first_line;
                test->expected_hunks.items[index].document_first_line += old_hunk.document_first_line;
            }
            // Hunks that do not fit stay one hunk, for the next compute job to resolve.
            if (new_index + test->expected_hunks.count + (old_hunk_count - old_index - 1) > test->hunk_capacity) {
                array_clear(&test->expected_hunks);
                *array_append(&test->expected_hunks) = old_hunk;
                test->expected_needs_compute = true;
                test->coverage.refine_into_full_hunks_count += 1;
            }
        }
        is_right = test->expected_hunks.count <= diff->hunks.count - new_index &&
                   hunks_are_equal(diff->hunks.items + new_index, test->expected_hunks.count, test->expected_hunks.items,
                                   test->expected_hunks.count);
        new_index += test->expected_hunks.count;
    }
    diff_test_expect(test, is_right && new_index == diff->hunks.count,
                     "refine replaces hunks by what diff_lines finds in them");
    touched_flags_set_from_ranges(&test->touched_flags, diff, test->followed_text.document_line_count);
    arena_rewind(&test->scratch, scratch_used_size);
}

// What the application does when it starts a compute job.
static void diff_test_take_snapshot(DiffTest *test) {
    if (test->diff.base_kind != DiffBaseKind::Present) return;
    arena_rewind(&test->snapshot_arena, 0);
    ASSERT(document_snapshot_create(&test->snapshot, &test->document, &test->snapshot_arena));
    model_text_read_document(&test->snapshot_text, &test->document);
    test->has_snapshot = true;
    test->has_computed_hunks = false;
    test->diff.needs_compute = false;
    test->expected_needs_compute = false;
}

// The job itself; it may run long after the snapshot was taken.
static void diff_test_compute(DiffTest *test, uint64_t work_limit) {
    if (!test->has_snapshot) return;
    array_clear(&test->computed_hunks);
    test->computed_hunks.capacity = minimum(test->hunk_capacity, TEST_HUNK_CAPACITY);
    JobControl control = {};
    DocumentDiffResult result =
        document_diff_compute(&test->snapshot, &test->base, work_limit, &test->computed_hunks, &control);
    test->computed_hunks.capacity = TEST_HUNK_CAPACITY;
    bool is_coarse = result == DocumentDiffResult::Coarse || result == DocumentDiffResult::TooManyHunks;
    diff_test_expect(test, result == DocumentDiffResult::Ok || is_coarse, "compute result");
    uint64_t computed_hunk_capacity = minimum(test->hunk_capacity, TEST_HUNK_CAPACITY);
    // Hunks that are coarser because the array is full are told apart from those the work limit cut short.
    diff_test_expect(test,
                     (result == DocumentDiffResult::TooManyHunks) ==
                         (is_coarse && test->computed_hunks.count == computed_hunk_capacity),
                     "TooManyHunks exactly when the coarse hunks fill the array");
    diff_test_expect(test,
                     hunks_describe_difference(test->computed_hunks.items, test->computed_hunks.count, &test->base_text,
                                               &test->snapshot_text),
                     "computed hunks describe the difference");
    model_diff(&test->base_text, &test->snapshot_text, &test->scratch, &test->expected_hunks);
    bool is_whole_diff = hunks_are_equal(test->computed_hunks.items, test->computed_hunks.count, test->expected_hunks.items,
                                         test->expected_hunks.count);
    if (result == DocumentDiffResult::Ok) diff_test_expect(test, is_whole_diff, "compute equals diff_lines");
    if (work_limit == UINT64_MAX && test->expected_hunks.count <= test->hunk_capacity) {
        diff_test_expect(test, result == DocumentDiffResult::Ok, "compute is exact when nothing limits it");
    }
    if (work_limit == UINT64_MAX && test->expected_hunks.count > computed_hunk_capacity) {
        diff_test_expect(test, result == DocumentDiffResult::TooManyHunks, "more hunks than fit are TooManyHunks");
    }
    if (is_coarse) test->coverage.coarse_compute_count += 1;
    if (result == DocumentDiffResult::TooManyHunks) test->coverage.too_many_hunks_compute_count += 1;
    test->has_snapshot = false;
    test->has_computed_hunks = true;
    test->is_computed_exact = result == DocumentDiffResult::Ok;
    test->computed_change_sequence = test->snapshot.change_sequence;
}

// Returns true when the hunks were installed.
static bool diff_test_install(DiffTest *test) {
    if (!test->has_computed_hunks) return false;
    DocumentDiff *diff = &test->diff;
    const DocumentChange *changes;
    uint64_t change_count;
    bool is_in_log = document_changes_since(&test->document, test->computed_change_sequence, &changes, &change_count);
    expected_hunks_set(test, test->computed_hunks.items, test->computed_hunks.count);
    uint64_t scratch_used_size = test->scratch.used_size;
    uint64_t flag_count_before = test->touched_flags.count;
    uint8_t *flags_before = arena_allocate(&test->scratch, flag_count_before + 1, 1);
    uint64_t hunk_count_before = diff->hunks.count;
    DiffHunk *hunks_before = arena_allocate_array<DiffHunk>(&test->scratch, hunk_count_before + 1);
    ASSERT(flags_before != nullptr && hunks_before != nullptr);
    if (hunk_count_before > 0) memcpy(hunks_before, diff->hunks.items, hunk_count_before * sizeof(DiffHunk));
    if (flag_count_before > 0) memcpy(flags_before, test->touched_flags.items, flag_count_before);
    array_clear(&test->touched_flags);
    uint8_t *flags = array_append(&test->touched_flags, test->snapshot.newline_count + 1);
    ASSERT(flags != nullptr);
    bool is_expected = is_in_log && test->computed_hunks.count <= test->hunk_capacity &&
                       model_follow_changes(&test->expected_hunks, test->hunk_capacity, &test->touched_flags, changes,
                                            change_count, test->base.hashes.count, &test->document);

    DocumentDiff before = *diff;
    bool is_installed = document_diff_set_hunks(diff, &test->document, test->computed_hunks.items,
                                                test->computed_hunks.count, test->computed_change_sequence);
    diff_test_expect(test, is_installed == is_expected, "set_hunks accepts what fits and is in the change log");
    if (is_installed) {
        diff_test_expect(test, diff->has_hunks && diff->followed_change_sequence == test->document.change_sequence,
                         "set_hunks catches up");
        diff_test_expect(
            test,
            hunks_are_equal(diff->hunks.items, diff->hunks.count, test->expected_hunks.items, test->expected_hunks.count),
            "set_hunks applies the changes since the snapshot");
        diff_test_expect(test, diff->hunks_generation > before.hunks_generation, "set_hunks starts a generation");
        if (change_count > 0) test->expected_needs_compute = true;
        test->coverage.installed_count += 1;
        if (change_count > 0) test->coverage.installed_with_changes_count += 1;
    } else {
        test->coverage.refused_install_count += 1;
        diff_test_expect(test,
                         diff->has_hunks == before.has_hunks &&
                             diff->followed_change_sequence == before.followed_change_sequence &&
                             diff->touched_range_count == before.touched_range_count &&
                             memcmp(diff->touched_ranges, before.touched_ranges, sizeof(before.touched_ranges)) == 0 &&
                             hunks_are_equal(diff->hunks.items, diff->hunks.count, hunks_before, hunk_count_before),
                         "a refused set_hunks leaves the diff as it was");
        test->expected_needs_compute = true;
        array_clear(&test->touched_flags);
        uint8_t *restored = array_append(&test->touched_flags, flag_count_before);
        ASSERT(restored != nullptr);
        if (flag_count_before > 0) memcpy(restored, flags_before, flag_count_before);
    }
    arena_rewind(&test->scratch, scratch_used_size);
    test->has_computed_hunks = false;
    return is_installed;
}

static String diff_test_edit_text(DiffTest *test, uint64_t kind) {
    uint64_t *random_state = &test->random_state;
    uint64_t start_offset = test->edit_bytes.count;
    if (kind == 2) *array_append(&test->edit_bytes) = (uint8_t)('a' + random_next(random_state) % 3);
    if (kind == 3) *array_append(&test->edit_bytes) = '\n';
    if (kind == 4) {
        *array_append(&test->edit_bytes) = '\r';
        *array_append(&test->edit_bytes) = '\n';
    }
    if (kind == 5) text_append_random_lines(&test->edit_bytes, 1 + random_next(random_state) % 3, 12, random_state);
    if (kind >= 6) {
        // Base text, with or without what ends its line, brings equal lines back.
        uint64_t base_line_count = test->base_text.lines.count;
        String line =
            base_line_count > 0 ? test->base_text.lines.items[random_next(random_state) % base_line_count] : String{};
        uint8_t *copy = array_append(&test->edit_bytes, line.size);
        ASSERT(copy != nullptr);
        if (line.size > 0) memcpy(copy, line.data, line.size);
        if (kind == 6) *array_append(&test->edit_bytes) = '\n';
    }
    return {test->edit_bytes.items + start_offset, test->edit_bytes.count - start_offset};
}

constexpr uint64_t TEST_EDIT_LIMIT = 48;
constexpr uint64_t TEST_DOCUMENT_SIZE_LIMIT = 1 << 16;

static void diff_test_edit(DiffTest *test) {
    uint64_t *random_state = &test->random_state;
    const Document *document = &test->document;
    array_clear(&test->edit_bytes);
    DocumentEdit edits[TEST_EDIT_LIMIT];
    uint64_t shape = random_next(random_state) % 16;
    uint64_t wanted_count =
        shape < 10 ? 1 : (shape < 14 ? 2 + random_next(random_state) % 4 : 1 + random_next(random_state) % TEST_EDIT_LIMIT);
    if (document->size > TEST_DOCUMENT_SIZE_LIMIT) wanted_count = 1;
    uint64_t offset = 0;
    for (uint64_t edit_count = 0; edit_count < wanted_count; edit_count++) {
        offset += random_next(random_state) % ((document->size - offset) / (wanted_count - edit_count) + 1);
        uint64_t removed_size = 0;
        uint64_t removal = random_next(random_state) % 6;
        if (removal == 0) removed_size = random_next(random_state) % 4;
        if (removal == 1) removed_size = random_next(random_state) % 40;
        if (removal == 2) {
            // To the end of the line, or of a line a few lines down.
            uint64_t line = document_line_at_offset(document, offset) + random_next(random_state) % 3;
            line = minimum(line, document_line_count(document) - 1);
            removed_size = document_line_range(document, line).end_offset - offset;
        }
        removed_size = minimum(removed_size, document->size - offset);
        if (document->size > TEST_DOCUMENT_SIZE_LIMIT) removed_size = document->size - offset;
        String inserted = diff_test_edit_text(test, random_next(random_state) % 8);
        if (removed_size == 0 && inserted.size == 0) inserted = diff_test_edit_text(test, 2);
        edits[edit_count] = {offset, removed_size, inserted};
        offset += removed_size;
    }
    document_apply_edits(&test->document, edits, wanted_count, test->round / 3);
}

static void diff_test_undo(DiffTest *test, bool is_redo) {
    uint64_t *random_state = &test->random_state;
    if (test->unfinished_kind != 0) {
        is_redo = test->unfinished_kind == 2;
    } else {
        uint64_t limit_kind = random_next(random_state) % 4;
        test->unfinished_edit_limit = limit_kind == 0 ? 1 : (limit_kind == 1 ? 3 : UINT64_MAX);
    }
    uint64_t undo_group;
    DocumentUndoResult result = is_redo ? document_redo(&test->document, test->unfinished_edit_limit, &undo_group)
                                        : document_undo(&test->document, test->unfinished_edit_limit, &undo_group);
    test->unfinished_kind = result == DocumentUndoResult::Unfinished ? (is_redo ? 2 : 1) : 0;
}

static void diff_test_step_checked(DiffTest *test, uint64_t operation, uint64_t parameter);

// Brings the diff to the exact state: everything followed and refined, and a compute result for
// the present content installed. Then the hunks are those of diff_lines for the whole texts.
static void diff_test_verify_exact(DiffTest *test) {
    while (test->unfinished_kind != 0) diff_test_step_checked(test, 1, 0);
    diff_test_step_checked(test, 3, 0);
    uint64_t line_limit = 1 + random_next(&test->random_state) % 6;
    for (uint64_t call = 0; test->diff.touched_range_count > 0 && test->diff.has_hunks; call++) {
        diff_test_step_checked(test, 4, line_limit);
        if (call > MODEL_LINE_CAPACITY) {
            diff_test_fail(test, "refine does not finish");
            break;
        }
    }
    if (test->diff.base_kind != DiffBaseKind::Present) return;
    diff_test_step_checked(test, 5, 0);
    diff_test_step_checked(test, 6, UINT64_MAX);
    bool is_exact = test->is_computed_exact;
    uint64_t generation_before = test->diff.hunks_generation;
    bool is_installed = diff_test_install(test);
    diff_test_check(test, generation_before);
    diff_test_expect(test, is_installed, "a result for the present content is installed");
    if (!is_installed) return;
    diff_test_expect(test, !test->diff.needs_compute && test->diff.touched_range_count == 0,
                     "an installed result leaves nothing to do");
    if (is_exact) {
        test->coverage.exact_state_count += 1;
        model_diff(&test->base_text, &test->followed_text, &test->scratch, &test->expected_hunks);
        diff_test_expect(test,
                         hunks_are_equal(test->diff.hunks.items, test->diff.hunks.count, test->expected_hunks.items,
                                         test->expected_hunks.count),
                         "the installed hunks are those of diff_lines for the whole texts");
    }
}

// Operations: 0 edit, 1 undo, 2 redo, 3 follow, 4 refine, 5 snapshot, 6 compute, 7 install,
// 8 the oldest changes leave the change log, 9 all of it up to the exact state.
static void diff_test_step_checked(DiffTest *test, uint64_t operation, uint64_t parameter) {
    uint64_t generation_before = test->diff.hunks_generation;
    if (operation <= 2 && test->unfinished_kind != 0) operation = test->unfinished_kind;
    if (operation == 0) diff_test_edit(test);
    if (operation == 1 || operation == 2) diff_test_undo(test, operation == 2);
    if (operation == 3) diff_test_follow(test);
    if (operation == 4) diff_test_refine(test, parameter);
    if (operation == 5) diff_test_take_snapshot(test);
    if (operation == 6) diff_test_compute(test, parameter);
    if (operation == 7) diff_test_install(test);
    if (operation == 8) array_remove(&test->document.changes, 0, parameter % (test->document.changes.count + 1));
    if (operation == 9) {
        diff_test_verify_exact(test);
        return;
    }
    diff_test_check(test, generation_before);
}

constexpr uint64_t REFINE_LINE_LIMITS[8] = {0, 1, 2, 3, 5, 10, 100, UINT64_MAX};

static void diff_test_run(DiffTest *test, uint64_t seed, uint64_t round_count, uint64_t line_limit, uint64_t hunk_capacity,
                          DiffBaseKind base_kind) {
    diff_test_open(test, seed, line_limit, hunk_capacity, base_kind);
    uint64_t *random_state = &test->random_state;
    diff_test_check(test, 0);
    if (seed % 2 == 0) diff_test_step_checked(test, 9, 0);
    for (test->round = 1; test->round <= round_count && test->failure_count == 0; test->round++) {
        uint64_t pick = random_next(random_state) % 40;
        if (pick < 14) {
            diff_test_step_checked(test, 0, 0);
        } else if (pick < 17) {
            diff_test_step_checked(test, 1, 0);
        } else if (pick < 19) {
            diff_test_step_checked(test, 2, 0);
        } else if (pick < 24) {
            diff_test_step_checked(test, 3, 0);
        } else if (pick < 30) {
            if (random_next(random_state) % 4 != 0) diff_test_step_checked(test, 3, 0);
            diff_test_step_checked(test, 4, REFINE_LINE_LIMITS[random_next(random_state) % 8]);
        } else if (pick < 32) {
            diff_test_step_checked(test, 5, 0);
        } else if (pick < 34) {
            diff_test_step_checked(test, 6,
                                   random_next(random_state) % 4 == 0 ? random_next(random_state) % 64 : UINT64_MAX);
        } else if (pick < 37) {
            diff_test_step_checked(test, 7, 0);
        } else if (pick < 38) {
            diff_test_step_checked(test, 8, random_next(random_state));
        } else {
            diff_test_step_checked(test, 9, 0);
        }
        if (random_next(random_state) % 2 == 0) diff_test_step_checked(test, 3, 0);
    }
    if (test->failure_count == 0) diff_test_step_checked(test, 9, 0);
    diff_test_close(test);
}

static void test_random_operations() {
    DiffTest test;
    diff_test_create(&test);
    uint64_t seed_count = memory_is_guarded() ? 100 : 300;
    uint64_t round_count = memory_is_guarded() ? 200 : 300;
    for (uint64_t seed = 1; seed <= seed_count && test.failure_count == 0; seed++) {
        // Every fifth seed with hardly any room for hunks, every sixteenth with long texts and many hunks.
        uint64_t hunk_capacity = seed % 5 == 0 ? 2 + seed % 7 : TEST_HUNK_CAPACITY;
        uint64_t line_limit = seed % 16 == 3 ? 4000 : 16 + seed * 37 % 300;
        diff_test_run(&test, seed, round_count, line_limit, hunk_capacity, DiffBaseKind::Present);
    }
    const DiffTestCoverage *coverage = &test.coverage;
    printf("random operations: %llu changes followed, hunks dropped %llu times without the change log and %llu times when "
           "full\n",
           (unsigned long long)coverage->followed_change_count, (unsigned long long)coverage->follow_without_log_count,
           (unsigned long long)coverage->follow_into_full_hunks_count);
    printf("  refine: %llu calls with touched ranges, %llu changed hunks, %llu found the hunks full, %llu left a hunk to "
           "compute; ranges at their limit %llu times\n",
           (unsigned long long)coverage->refined_call_count, (unsigned long long)coverage->refine_changing_call_count,
           (unsigned long long)coverage->refine_into_full_hunks_count,
           (unsigned long long)coverage->refine_beyond_limits_count,
           (unsigned long long)coverage->full_touched_ranges_count);
    printf("  compute: %llu coarse, %llu of them with too many hunks; set_hunks: %llu installed, %llu of them with changes "
           "since, %llu refused; exact states "
           "%llu; "
           "at most %llu hunks\n",
           (unsigned long long)coverage->coarse_compute_count, (unsigned long long)coverage->too_many_hunks_compute_count,
           (unsigned long long)coverage->installed_count, (unsigned long long)coverage->installed_with_changes_count,
           (unsigned long long)coverage->refused_install_count, (unsigned long long)coverage->exact_state_count,
           (unsigned long long)coverage->hunk_count_maximum);
    CHECK(coverage->follow_without_log_count > 0 && coverage->follow_into_full_hunks_count > 0);
    CHECK(coverage->refine_changing_call_count > 0 && coverage->refine_into_full_hunks_count > 0);
    CHECK(coverage->too_many_hunks_compute_count > 0 &&
          coverage->too_many_hunks_compute_count < coverage->coarse_compute_count);
    CHECK(coverage->installed_with_changes_count > 0 && coverage->refused_install_count > 0 &&
          coverage->exact_state_count > 0);
    CHECK(coverage->full_touched_ranges_count > 0);
    diff_test_destroy(&test);
}

// Hunks that could be those of some base for a document of `line_count` lines: follow does not
// look at the texts, so any hunks that ascend, do not touch and lie inside the document will do.
static void hunks_fill_randomly(Array<DiffHunk> *hunks, uint64_t line_count, uint64_t density, uint64_t *random_state) {
    array_clear(hunks);
    uint64_t base_line = 0;
    uint64_t line = 0;
    for (;;) {
        uint64_t equal_line_count = random_next(random_state) % density + (hunks->count > 0 ? 1 : 0);
        if (equal_line_count > line_count - line || hunks->count == hunks->capacity) break;
        base_line += equal_line_count;
        line += equal_line_count;
        uint64_t hunk_line_count = minimum(random_next(random_state) % 4, line_count - line);
        uint64_t base_line_count = random_next(random_state) % 4;
        if (hunk_line_count == 0 && base_line_count == 0) base_line_count = 1;
        *array_append(hunks) = {base_line, base_line_count, line, hunk_line_count};
        base_line += base_line_count;
        line += hunk_line_count;
    }
}

// One document_apply_edits call with up to `edit_limit` edits at ascending lines: lines are
// split, joined with the next, changed in place, removed and added in groups.
static void document_edit_lines_randomly(Document *document, uint64_t edit_limit, uint64_t undo_group, Arena *scratch,
                                         uint64_t *random_state) {
    uint64_t scratch_used_size = scratch->used_size;
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(scratch, edit_limit);
    ASSERT(edits != nullptr);
    uint64_t line_count = document_line_count(document);
    uint64_t wanted_count = 1 + random_next(random_state) % edit_limit;
    uint64_t edit_count = 0;
    uint64_t line = 0;
    while (edit_count < wanted_count) {
        line += random_next(random_state) % (2 * line_count / wanted_count + 1);
        if (line >= line_count) break;
        LineRange range = document_line_range(document, line);
        uint64_t kind = random_next(random_state) % 8;
        DocumentEdit edit = {range.start_offset, 0, string_literal("y")};
        if (kind == 1) edit.inserted = string_literal("\n");
        if (kind == 2) edit.inserted = string_literal("a\nb\nc\n");
        if (kind == 3) edit = {range.content_end_offset, range.end_offset - range.content_end_offset, String{}};
        if (kind == 4) {
            uint64_t last_line = minimum(line + random_next(random_state) % 4, line_count - 1);
            edit = {range.start_offset, document_line_range(document, last_line).end_offset - range.start_offset, String{}};
            line = last_line;
        }
        if (kind == 5) edit = {range.start_offset, range.content_end_offset - range.start_offset, string_literal("z")};
        if (edit.removed_size > 0 || edit.inserted.size > 0) edits[edit_count++] = edit;
        line += 1;
    }
    if (edit_count > 0) ASSERT(document_apply_edits(document, edits, edit_count, undo_group));
    arena_rewind(scratch, scratch_used_size);
}

// Follow against diff_hunks_apply_change called for one change after the other, with many hunks
// and with the changes of several calls, undone and redone, waiting to be applied at once.
static void test_follow_against_one_by_one() {
    constexpr uint64_t HUNK_CAPACITY = 1 << 14;
    Array<uint8_t> text = array_create<uint8_t>(1 << 16);
    Array<DiffHunk> hunks = array_create<DiffHunk>(HUNK_CAPACITY);
    Array<DiffHunk> expected_hunks = array_create<DiffHunk>(HUNK_CAPACITY);
    Array<uint8_t> touched_flags = array_create<uint8_t>(MODEL_LINE_CAPACITY);
    Arena scratch = arena_create(16ull << 20);
    uint64_t seed_count = memory_is_guarded() ? 200 : 600;
    uint64_t dropped_count = 0;
    uint64_t followed_change_count = 0;
    uint64_t failure_count = 0;
    for (uint64_t seed = 1; seed <= seed_count && failure_count < 3; seed++) {
        uint64_t random_state = seed;
        uint64_t line_count = 1 + random_next(&random_state) % 4000;
        array_clear(&text);
        // The last line has no newline: every line is one that hunks can hold.
        for (uint64_t line = 0; line < line_count; line++) {
            *array_append(&text) = 'x';
            if (line + 1 < line_count) *array_append(&text) = '\n';
        }
        Document document;
        ASSERT(document_create(&document, String{text.items, text.count}, 0, nullptr));
        hunks.capacity = HUNK_CAPACITY;
        hunks_fill_randomly(&hunks, line_count, 1 + random_next(&random_state) % 20, &random_state);
        // Sometimes with hardly any room, so that the hunks stop fitting on the way.
        uint64_t hunk_capacity =
            seed % 4 == 0 ? maximum<uint64_t>(hunks.count + random_next(&random_state) % 8, 1) : HUNK_CAPACITY;
        DocumentDiff diff;
        document_diff_create_with_hunk_capacity(&diff, hunk_capacity);
        document_diff_set_base(&diff, &document, DiffBaseKind::Present, UINT64_MAX);
        bool is_followed = seed % 2 == 0;
        if (is_followed)
            CHECK(document_diff_set_hunks(&diff, &document, hunks.items, hunks.count, document.change_sequence));
        array_clear(&touched_flags);
        ASSERT(array_append(&touched_flags, line_count) != nullptr);

        uint64_t start_change_sequence = document.change_sequence;
        uint64_t call_count = 1 + random_next(&random_state) % 5;
        for (uint64_t call = 0; call < call_count; call++) {
            uint64_t operation = random_next(&random_state) % 6;
            uint64_t undo_group;
            if (operation == 0) {
                document_undo(&document, UINT64_MAX, &undo_group);
            } else if (operation == 1) {
                document_redo(&document, UINT64_MAX, &undo_group);
            } else {
                uint64_t edit_limit = operation == 2 ? 2 : (operation == 3 ? 20 : 400);
                document_edit_lines_randomly(&document, edit_limit, call, &scratch, &random_state);
            }
        }

        const DocumentChange *changes;
        uint64_t change_count;
        ASSERT(document_changes_since(&document, start_change_sequence, &changes, &change_count));
        array_clear(&expected_hunks);
        memcpy(array_append(&expected_hunks, hunks.count), hunks.items, hunks.count * sizeof(DiffHunk));
        bool is_expected = model_follow_changes(&expected_hunks, hunk_capacity, &touched_flags, changes, change_count,
                                                UINT64_MAX, &document);
        bool is_applied;
        if (is_followed) {
            document_diff_follow(&diff, &document);
            is_applied = diff.has_hunks;
        } else {
            is_applied = document_diff_set_hunks(&diff, &document, hunks.items, hunks.count, start_change_sequence);
        }
        bool is_right =
            is_applied == is_expected && diff.hunks.capacity == hunk_capacity && diff.staged_hunks.capacity == hunk_capacity;
        if (is_applied) {
            is_right = is_right &&
                       hunks_are_equal(diff.hunks.items, diff.hunks.count, expected_hunks.items, expected_hunks.count) &&
                       touched_ranges_are_valid(&diff, document_line_count(&document)) &&
                       touched_flags_equal_ranges(&touched_flags, &diff) &&
                       diff.followed_change_sequence == document.change_sequence;
            followed_change_count += change_count;
        } else {
            is_right =
                is_right && diff.hunks.count == 0 && diff.touched_range_count == 0 && !diff.has_hunks && diff.needs_compute;
            dropped_count += 1;
        }
        CHECK(is_right);
        if (!is_right) {
            printf("test_follow_against_one_by_one: seed %llu\n", (unsigned long long)seed);
            failure_count += 1;
        }
        document_diff_destroy(&diff);
        document_destroy(&document);
    }
    printf("follow against one by one: %llu changes, hunks did not fit %llu times\n",
           (unsigned long long)followed_change_count, (unsigned long long)dropped_count);
    CHECK(dropped_count > 0 && followed_change_count > 0);
    arena_destroy(&scratch);
    array_destroy(&text);
    hunks.capacity = HUNK_CAPACITY;
    array_destroy(&hunks);
    array_destroy(&expected_hunks);
    array_destroy(&touched_flags);
}

static double milliseconds_since(uint64_t start_time) {
    return (double)(time_now_nanoseconds() - start_time) / 1e6;
}

// A small document with a base and exact hunks, for the tests that follow single edits.
struct Fixture {
    ModelText base_text;
    ModelText original_text;
    ModelText document_text;
    DiffBase base;
    Document document;
    DocumentDiff diff;
    Array<DiffHunk> computed_hunks;
    Arena scratch;
};

// Runs a compute job for the present content and installs its result.
static bool fixture_compute(Fixture *fixture) {
    uint64_t scratch_used_size = fixture->scratch.used_size;
    DocumentSnapshot snapshot;
    ASSERT(document_snapshot_create(&snapshot, &fixture->document, &fixture->scratch));
    fixture->diff.needs_compute = false;
    array_clear(&fixture->computed_hunks);
    DocumentDiffResult result =
        document_diff_compute(&snapshot, &fixture->base, UINT64_MAX, &fixture->computed_hunks, nullptr);
    arena_rewind(&fixture->scratch, scratch_used_size);
    return result == DocumentDiffResult::Ok &&
           document_diff_set_hunks(&fixture->diff, &fixture->document, fixture->computed_hunks.items,
                                   fixture->computed_hunks.count, snapshot.change_sequence);
}

static void fixture_open(Fixture *fixture, String base_content, String document_content) {
    *fixture = {};
    model_text_create(&fixture->base_text);
    model_text_create(&fixture->original_text);
    model_text_create(&fixture->document_text);
    fixture->computed_hunks = array_create<DiffHunk>(TEST_HUNK_CAPACITY);
    fixture->scratch = arena_create(64ull << 20);
    model_text_set(&fixture->base_text, base_content);
    model_text_set(&fixture->original_text, document_content);
    ASSERT(diff_base_create(&fixture->base, model_text_string(&fixture->base_text), nullptr) == DiffBaseResult::Ok);
    ASSERT(document_create(&fixture->document, model_text_string(&fixture->original_text), 1, nullptr));
    document_diff_create(&fixture->diff);
    document_diff_set_base(&fixture->diff, &fixture->document, DiffBaseKind::Present, fixture->base.hashes.count);
    CHECK(fixture_compute(fixture));
}

static void fixture_close(Fixture *fixture) {
    document_diff_destroy(&fixture->diff);
    document_destroy(&fixture->document);
    diff_base_destroy(&fixture->base);
    model_text_destroy(&fixture->base_text);
    model_text_destroy(&fixture->original_text);
    model_text_destroy(&fixture->document_text);
    array_destroy(&fixture->computed_hunks);
    arena_destroy(&fixture->scratch);
}

static void fixture_edit(Fixture *fixture, uint64_t offset, uint64_t removed_size, String inserted) {
    DocumentEdit edit = {offset, removed_size, inserted};
    CHECK(document_apply_edits(&fixture->document, &edit, 1, fixture->document.change_sequence));
}

// True when the hunks are a correct description of the difference to the present content.
static bool fixture_hunks_are_valid(Fixture *fixture) {
    model_text_read_document(&fixture->document_text, &fixture->document);
    return fixture->diff.has_hunks && fixture->diff.followed_change_sequence == fixture->document.change_sequence &&
           hunks_describe_difference(fixture->diff.hunks.items, fixture->diff.hunks.count, &fixture->base_text,
                                     &fixture->document_text) &&
           touched_ranges_are_valid(&fixture->diff, fixture->document_text.document_line_count);
}

static bool fixture_has_hunks(const Fixture *fixture, const DiffHunk *hunks, uint64_t hunk_count) {
    return hunks_are_equal(fixture->diff.hunks.items, fixture->diff.hunks.count, hunks, hunk_count);
}

static void test_typed_character_removed_again() {
    Fixture fixture;
    String content = string_literal("one\ntwo\nthree\nfour\n");
    fixture_open(&fixture, content, content);
    CHECK(fixture.diff.hunks.count == 0 && !fixture.diff.needs_compute);
    uint64_t generation = fixture.diff.hunks_generation;

    fixture_edit(&fixture, 5, 0, string_literal("x"));
    document_diff_follow(&fixture.diff, &fixture.document);
    DiffHunk modified = {1, 1, 1, 1};
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, &modified, 1));
    CHECK(fixture.diff.needs_compute && fixture.diff.hunks_generation > generation);
    CHECK(fixture.diff.touched_range_count == 1 && fixture.diff.touched_ranges[0].first_line == 1 &&
          fixture.diff.touched_ranges[0].line_count == 1);

    // The line differs: refine finds the same hunk and has nothing left to look at.
    generation = fixture.diff.hunks_generation;
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 100, &fixture.scratch));
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, &modified, 1));
    CHECK(fixture.diff.touched_range_count == 0 && fixture.diff.hunks_generation == generation);
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 100, &fixture.scratch));

    fixture_edit(&fixture, 5, 1, String{});
    document_diff_follow(&fixture.diff, &fixture.document);
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, &modified, 1));
    generation = fixture.diff.hunks_generation;
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 100, &fixture.scratch));
    CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == 0);
    CHECK(fixture.diff.hunks_generation > generation && fixture.diff.needs_compute);
    CHECK(fixture.scratch.used_size == 0);
    fixture_close(&fixture);
}

static void test_return_at_line_end() {
    Fixture fixture;
    String content = string_literal("one\ntwo\nthree\nfour");
    fixture_open(&fixture, content, content);

    fixture_edit(&fixture, 7, 0, string_literal("\n"));
    document_diff_follow(&fixture.diff, &fixture.document);
    DiffHunk followed = {1, 1, 1, 2};
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, &followed, 1));
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 100, &fixture.scratch));
    DiffHunk added = {2, 0, 2, 1};
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, &added, 1));

    // At the end of the last line, which has no line terminator: with one it is another line.
    fixture_edit(&fixture, fixture.document.size, 0, string_literal("\r\n"));
    document_diff_follow(&fixture.diff, &fixture.document);
    CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == 2);
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 100, &fixture.scratch));
    DiffHunk both[2] = {{2, 0, 2, 1}, {3, 1, 4, 1}};
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, both, 2));

    // Joining the lines again restores the base text.
    fixture_edit(&fixture, fixture.document.size - 2, 2, String{});
    fixture_edit(&fixture, 7, 1, String{});
    document_diff_follow(&fixture.diff, &fixture.document);
    CHECK(fixture_hunks_are_valid(&fixture));
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 100, &fixture.scratch));
    CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == 0);
    fixture_close(&fixture);
}

static void test_refine_line_limit() {
    Fixture fixture;
    String content = string_literal("0\n1\n2\n3\n4\n5\n6\n7\n8\n9\n");
    fixture_open(&fixture, content, content);
    // Three lines typed into and restored within one frame.
    for (uint64_t line = 2; line <= 6; line += 2) {
        fixture_edit(&fixture, line * 2, 0, string_literal("x"));
        fixture_edit(&fixture, line * 2, 1, String{});
    }
    document_diff_follow(&fixture.diff, &fixture.document);
    CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == 3 && fixture.diff.touched_range_count == 3);

    CHECK(document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 0, &fixture.scratch));
    CHECK(fixture.diff.hunks.count == 3 && fixture.diff.touched_range_count == 3);
    // A hunk of one line against one line costs two lines.
    CHECK(document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 1, &fixture.scratch));
    CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == 2 && fixture.diff.touched_range_count == 2);
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 3, &fixture.scratch));
    CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == 0 && fixture.diff.touched_range_count == 0);
    fixture_close(&fixture);
}

// With an Absent base one hunk covers every line whatever happens; with no base there are no hunks.
static void test_absent_and_no_base() {
    DiffTest test;
    diff_test_create(&test);
    uint64_t seed_count = memory_is_guarded() ? 6 : 40;
    for (uint64_t seed = 1; seed <= seed_count && test.failure_count == 0; seed++) {
        diff_test_run(&test, seed, 150, 100, seed % 4 == 0 ? 1 : TEST_HUNK_CAPACITY,
                      seed % 2 == 0 ? DiffBaseKind::None : DiffBaseKind::Absent);
    }
    diff_test_destroy(&test);

    Fixture fixture;
    fixture_open(&fixture, string_literal("a\nb\n"), string_literal("a\nc\nb\n"));
    DiffHunk computed = fixture.diff.hunks.items[0];
    CHECK(fixture.diff.hunks.count == 1);
    for (uint32_t kind = 0; kind < 2; kind++) {
        document_diff_set_base(&fixture.diff, &fixture.document, kind == 0 ? DiffBaseKind::Absent : DiffBaseKind::None, 0);
        fixture_edit(&fixture, 0, 0, string_literal("x\ny\n"));
        // A result of a job that was started for the base before is not installed, and nothing
        // is refined or asks for a job.
        DocumentDiff before = fixture.diff;
        CHECK(!document_diff_set_hunks(&fixture.diff, &fixture.document, &computed, 1, fixture.document.change_sequence));
        CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 100, &fixture.scratch));
        CHECK(memcmp(&before, &fixture.diff, sizeof(before)) == 0);
        document_diff_follow(&fixture.diff, &fixture.document);
        CHECK(!fixture.diff.needs_compute && fixture.diff.touched_range_count == 0);
        CHECK(fixture.diff.followed_change_sequence == fixture.document.change_sequence);
        if (kind == 0) {
            DiffHunk whole = {0, 0, 0, document_diffed_line_count(&fixture.document)};
            CHECK(fixture.diff.has_hunks && fixture_has_hunks(&fixture, &whole, 1));
            CHECK(fixture.diff.hunks_generation > before.hunks_generation);
        } else {
            CHECK(!fixture.diff.has_hunks && fixture.diff.hunks.count == 0);
        }
    }
    fixture_close(&fixture);
}

// A compute result is installed only while the change log reaches back to its snapshot.
static void test_old_compute_result() {
    Fixture fixture;
    fixture_open(&fixture, string_literal("a\nb\nc\nd\n"), string_literal("a\nB\nc\nd\n"));
    DiffHunk computed = {1, 1, 1, 1};
    CHECK(fixture_has_hunks(&fixture, &computed, 1));
    uint64_t snapshot_change_sequence = fixture.document.change_sequence;

    fixture_edit(&fixture, 6, 0, string_literal("x"));
    fixture_edit(&fixture, 0, 0, string_literal("\n"));
    // The line typed into stands alone; the new line in front touches the hunk that was computed.
    DiffHunk after_first_edit[2] = {{1, 1, 1, 1}, {3, 1, 3, 1}};
    DiffHunk followed[2] = {{0, 2, 0, 3}, {3, 1, 4, 1}};
    CHECK(document_diff_set_hunks(&fixture.diff, &fixture.document, &computed, 1, snapshot_change_sequence));
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, followed, 2));
    CHECK(fixture.diff.needs_compute && fixture.diff.touched_range_count == 2);
    CHECK(fixture.diff.touched_ranges[0].first_line == 0 && fixture.diff.touched_ranges[0].line_count == 2);
    CHECK(fixture.diff.touched_ranges[1].first_line == 4 && fixture.diff.touched_ranges[1].line_count == 1);

    // The oldest change leaves the change log: the same result can no longer be brought up to date.
    array_remove(&fixture.document.changes, 0, 1);
    fixture.diff.needs_compute = false;
    DocumentDiff before = fixture.diff;
    CHECK(!document_diff_set_hunks(&fixture.diff, &fixture.document, &computed, 1, snapshot_change_sequence));
    CHECK(fixture.diff.needs_compute);
    fixture.diff.needs_compute = false;
    CHECK(memcmp(&before, &fixture.diff, sizeof(before)) == 0);
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, followed, 2));

    // Sequences the document never had: before it was created, and in its future.
    CHECK(!document_diff_set_hunks(&fixture.diff, &fixture.document, &computed, 1, 0));
    CHECK(!document_diff_set_hunks(&fixture.diff, &fixture.document, &computed, 1, fixture.document.change_sequence + 1));
    CHECK(fixture.diff.needs_compute && fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, followed, 2));

    // Hunks that cannot be those of this document are refused as well.
    DiffHunk beyond_document[2] = {{0, 1, 0, 1}, {5, 1, 5, 2}};
    CHECK(document_line_count(&fixture.document) == 6);
    DiffHunk behind_document = {7, 1, 7, 0};
    CHECK(!document_diff_set_hunks(&fixture.diff, &fixture.document, beyond_document, 2, fixture.document.change_sequence));
    CHECK(!document_diff_set_hunks(&fixture.diff, &fixture.document, &behind_document, 1, fixture.document.change_sequence));
    CHECK(fixture.diff.needs_compute && fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, followed, 2));

    // One change later is still in reach.
    CHECK(document_diff_set_hunks(&fixture.diff, &fixture.document, after_first_edit, 2,
                                  fixture.document.change_sequence - 1));
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, followed, 2));

    // Follow loses the hunks the same way and gets them back from the next job.
    fixture_edit(&fixture, 0, 0, string_literal("y"));
    fixture_edit(&fixture, 0, 0, string_literal("y"));
    array_remove(&fixture.document.changes, 0, fixture.document.changes.count - 1);
    uint64_t generation = fixture.diff.hunks_generation;
    document_diff_follow(&fixture.diff, &fixture.document);
    CHECK(!fixture.diff.has_hunks && fixture.diff.hunks.count == 0 && fixture.diff.touched_range_count == 0);
    CHECK(fixture.diff.needs_compute && fixture.diff.hunks_generation > generation);
    CHECK(fixture.diff.followed_change_sequence == fixture.document.change_sequence);
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 100, &fixture.scratch));
    fixture_edit(&fixture, 0, 0, string_literal("y"));
    document_diff_follow(&fixture.diff, &fixture.document);
    CHECK(!fixture.diff.has_hunks && fixture.diff.followed_change_sequence == fixture.document.change_sequence);
    CHECK(fixture_compute(&fixture));
    CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == 3 && !fixture.diff.needs_compute);
    fixture_close(&fixture);
}

// A compute result in an array of the capacity of the diff's own is taken without a copy, and the
// caller gets the diff's empty array for it; an array of another capacity is copied. Both follow
// the changes since the snapshot and refuse what set_hunks refuses.
static void test_take_hunks() {
    Fixture fixture;
    fixture_open(&fixture, string_literal("a\nb\nc\nd\n"), string_literal("a\nB\nc\nd\n"));
    uint64_t capacity = fixture.diff.hunks.capacity;
    CHECK(fixture.diff.staged_hunks.capacity == capacity);
    uint64_t snapshot_change_sequence = fixture.document.change_sequence;
    fixture_edit(&fixture, 6, 0, string_literal("x"));
    fixture_edit(&fixture, 0, 0, string_literal("\n"));
    DiffHunk followed[2] = {{0, 2, 0, 3}, {3, 1, 4, 1}};

    for (uint32_t round = 0; round < 2; round += 1) {
        bool is_same_capacity = round == 0;
        Array<DiffHunk> computed = array_create<DiffHunk>(is_same_capacity ? capacity : capacity + 1);
        *array_append(&computed) = {1, 1, 1, 1};
        const DiffHunk *computed_items = computed.items;
        const DiffHunk *staged_items = fixture.diff.staged_hunks.items;
        uint64_t generation = fixture.diff.hunks_generation;
        CHECK(document_diff_take_hunks(&fixture.diff, &fixture.document, &computed, snapshot_change_sequence));
        CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, followed, 2));
        CHECK(fixture.diff.hunks_generation > generation && fixture.diff.needs_compute);
        CHECK(fixture.diff.hunks.capacity == capacity && fixture.diff.staged_hunks.capacity == capacity);
        CHECK(fixture.diff.staged_hunks.count == 0 && computed.count == 0);
        CHECK((fixture.diff.hunks.items == computed_items) == is_same_capacity);
        CHECK((computed.items == staged_items) == is_same_capacity);
        array_destroy(&computed);
    }

    // What cannot be brought up to date is refused, and the diff keeps its hunks.
    Array<DiffHunk> computed = array_create<DiffHunk>(capacity);
    *array_append(&computed) = {1, 1, 1, 1};
    fixture.diff.needs_compute = false;
    CHECK(!document_diff_take_hunks(&fixture.diff, &fixture.document, &computed, fixture.document.change_sequence + 1));
    CHECK(computed.count == 0 && fixture.diff.needs_compute && fixture.diff.staged_hunks.count == 0);
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, followed, 2));
    *array_append(&computed) = {7, 1, 7, 0};
    CHECK(!document_diff_take_hunks(&fixture.diff, &fixture.document, &computed, fixture.document.change_sequence));
    CHECK(computed.count == 0 && fixture_has_hunks(&fixture, followed, 2));
    CHECK(fixture.diff.hunks.capacity == capacity && fixture.diff.staged_hunks.capacity == capacity);
    array_destroy(&computed);
    fixture_close(&fixture);
}

// Calls refine until nothing is left and returns the number of calls, or 0 when that takes more
// than `call_limit` calls.
static uint64_t fixture_refine_all(Fixture *fixture, uint64_t line_limit, uint64_t call_limit) {
    for (uint64_t call_count = 1; call_count <= call_limit; call_count++) {
        if (!document_diff_refine(&fixture->diff, &fixture->document, &fixture->base, line_limit, &fixture->scratch))
            return call_count;
    }
    return 0;
}

// DOCUMENT_EDITS_PER_CALL_LIMIT edits in one call, each in a line of its own, then all of them
// undone: follow sees 65536 changes that descend through the document, then 65536 that ascend.
static void test_many_edits_in_one_call() {
    constexpr uint64_t EDIT_COUNT = DOCUMENT_EDITS_PER_CALL_LIMIT;
    constexpr uint64_t LINE_COUNT = 150000;
    constexpr uint64_t LINE_SIZE = 8;
    Array<uint8_t> content = array_create<uint8_t>(LINE_COUNT * LINE_SIZE);
    for (uint64_t line = 0; line < LINE_COUNT; line++) {
        char bytes[LINE_SIZE + 1];
        snprintf(bytes, sizeof(bytes), "%07llu\n", (unsigned long long)line);
        memcpy(array_append(&content, LINE_SIZE), bytes, LINE_SIZE);
    }
    Array<DocumentEdit> edits = array_create<DocumentEdit>(EDIT_COUNT);
    Fixture fixture;
    fixture_open(&fixture, String{content.items, content.count}, String{content.items, content.count});
    CHECK(fixture.diff.hunks.count == 0);

    for (uint32_t kind = 0; kind < 2; kind++) {
        // First a character into every second line, then a new line in front of every second line.
        array_clear(&edits);
        for (uint64_t index = 0; index < EDIT_COUNT; index++) {
            *array_append(&edits) = {index * 2 * LINE_SIZE, 0, kind == 0 ? string_literal("y") : string_literal("new\n")};
        }
        CHECK(document_apply_edits(&fixture.document, edits.items, edits.count, kind));
        uint64_t start_time = time_now_nanoseconds();
        uint64_t thread_start_time = test_thread_time_nanoseconds();
        document_diff_follow(&fixture.diff, &fixture.document);
        uint64_t follow_thread_time = test_thread_time_nanoseconds() - thread_start_time;
        double follow_time = milliseconds_since(start_time);
        CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == EDIT_COUNT);
        CHECK(fixture.diff.touched_range_count == DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT && fixture.diff.needs_compute);
        bool is_right = true;
        for (uint64_t index = 0; index < EDIT_COUNT; index++) {
            DiffHunk expected = kind == 0 ? DiffHunk{index * 2, 1, index * 2, 1} : DiffHunk{index * 2, 1, index * 3, 2};
            is_right = is_right && memcmp(&fixture.diff.hunks.items[index], &expected, sizeof(expected)) == 0;
        }
        CHECK(is_right);

        start_time = time_now_nanoseconds();
        uint64_t refine_call_count = fixture_refine_all(&fixture, 4096, EDIT_COUNT);
        double refine_time = milliseconds_since(start_time);
        CHECK(refine_call_count > 0 && fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == EDIT_COUNT);
        if (kind == 1) {
            DiffHunk added = {EDIT_COUNT * 2 - 2, 0, EDIT_COUNT * 3 - 3, 1};
            CHECK(memcmp(&fixture.diff.hunks.items[EDIT_COUNT - 1], &added, sizeof(added)) == 0);
        }

        uint64_t undo_group;
        CHECK(document_undo(&fixture.document, UINT64_MAX, &undo_group) == DocumentUndoResult::Finished);
        start_time = time_now_nanoseconds();
        thread_start_time = test_thread_time_nanoseconds();
        document_diff_follow(&fixture.diff, &fixture.document);
        uint64_t undo_follow_thread_time = test_thread_time_nanoseconds() - thread_start_time;
        double undo_follow_time = milliseconds_since(start_time);
        CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == EDIT_COUNT);
        start_time = time_now_nanoseconds();
        uint64_t undo_refine_call_count = fixture_refine_all(&fixture, 4096, EDIT_COUNT);
        double undo_refine_time = milliseconds_since(start_time);
        CHECK(undo_refine_call_count > 0 && fixture_hunks_are_valid(&fixture) && fixture.diff.hunks.count == 0);
        printf("%llu edits in one call that %s: follow %.2f ms, refine %.2f ms in %llu calls; undone: follow %.2f ms, "
               "refine %.2f ms in %llu calls\n",
               (unsigned long long)EDIT_COUNT, kind == 0 ? "change lines" : "add lines", follow_time, refine_time,
               (unsigned long long)refine_call_count, undo_follow_time, undo_refine_time,
               (unsigned long long)undo_refine_call_count);
        // One by one the changes would move 2^31 hunks, which takes seconds of processor time.
        CHECK(follow_thread_time < 1000000000 && undo_follow_thread_time < 1000000000);
    }
    fixture_close(&fixture);
    array_destroy(&edits);
    array_destroy(&content);
}

constexpr uint64_t BIG_LINE_SIZE = 40;

// `line_count` lines of BIG_LINE_SIZE bytes, all different. With an interval, every line whose
// index is half an interval behind a multiple of it differs from the same line without one.
static void big_text_fill(Array<uint8_t> *bytes, uint64_t line_count, uint64_t changed_line_interval) {
    array_clear(bytes);
    uint8_t *line_bytes = array_append(bytes, line_count * BIG_LINE_SIZE);
    ASSERT(line_bytes != nullptr);
    for (uint64_t line = 0; line < line_count; line++, line_bytes += BIG_LINE_SIZE) {
        for (uint64_t index = 0; index < BIG_LINE_SIZE - 1; index++)
            line_bytes[index] = (uint8_t)('a' + (line + index) % 26);
        uint64_t number = line;
        for (uint64_t digit = 0; digit < 10; digit++, number /= 10) line_bytes[9 - digit] = (uint8_t)('0' + number % 10);
        line_bytes[10] = ' ';
        if (changed_line_interval > 0 && line % changed_line_interval == changed_line_interval / 2) line_bytes[11] = '#';
        line_bytes[BIG_LINE_SIZE - 1] = '\n';
    }
}

struct KeystrokeTimes {
    uint64_t follow_time;
    uint64_t refine_time;
    uint64_t follow_thread_time;   // processor time of the calling thread, which a CHECK judges
    uint64_t refine_thread_time;
    uint64_t follow_back_time;
    uint64_t refine_back_time;
};

// Inserts `inserted` at `offset`, follows and refines; removes it again, follows and refines.
// Returns false when the hunks were not `hunk_count` and one more in between.
static bool keystroke_measure(Document *document, DocumentDiff *diff, const DiffBase *base, uint64_t offset, String inserted,
                              uint64_t hunk_count, Arena *scratch, KeystrokeTimes *times) {
    DocumentEdit insertion = {offset, 0, inserted};
    DocumentEdit removal = {offset, inserted.size, String{}};
    bool is_right = document_apply_edits(document, &insertion, 1, document->change_sequence);
    TestTimes start_times = test_times_now();
    document_diff_follow(diff, document);
    TestTimes follow_times = test_times_since(start_times);
    start_times = test_times_now();
    bool is_left = document_diff_refine(diff, document, base, 4096, scratch);
    TestTimes refine_times = test_times_since(start_times);
    times->follow_time += follow_times.clock_nanoseconds;
    times->refine_time += refine_times.clock_nanoseconds;
    times->follow_thread_time += follow_times.thread_nanoseconds;
    times->refine_thread_time += refine_times.thread_nanoseconds;
    is_right = is_right && !is_left && diff->has_hunks && diff->hunks.count == hunk_count + 1;

    is_right = is_right && document_apply_edits(document, &removal, 1, document->change_sequence);
    uint64_t start_time = time_now_nanoseconds();
    document_diff_follow(diff, document);
    uint64_t followed_time = time_now_nanoseconds();
    is_left = document_diff_refine(diff, document, base, 4096, scratch);
    uint64_t refined_time = time_now_nanoseconds();
    times->follow_back_time += followed_time - start_time;
    times->refine_back_time += refined_time - followed_time;
    return is_right && !is_left && diff->has_hunks && diff->hunks.count == hunk_count;
}

static void keystroke_times_print(const char *what, const KeystrokeTimes *times, uint64_t round_count) {
    printf("  %s: follow %.2f us, refine %.2f us; removed again: follow %.2f us, refine %.2f us\n", what,
           (double)times->follow_time / 1e3 / (double)round_count, (double)times->refine_time / 1e3 / (double)round_count,
           (double)times->follow_back_time / 1e3 / (double)round_count,
           (double)times->refine_back_time / 1e3 / (double)round_count);
}

// A document of `line_count` lines that differs from its base in every `changed_line_interval`th
// line: the times of the two jobs, and of follow and refine around single keystrokes.
static void test_big_document(uint64_t line_count, uint64_t changed_line_interval) {
    Array<uint8_t> base_bytes = array_create<uint8_t>(line_count * BIG_LINE_SIZE);
    Array<uint8_t> document_bytes = array_create<uint8_t>(line_count * BIG_LINE_SIZE);
    big_text_fill(&base_bytes, line_count, 0);
    big_text_fill(&document_bytes, line_count, changed_line_interval);
    uint64_t hunk_count = line_count / changed_line_interval;
    Arena arena = arena_create(64ull << 20);

    DiffBase base;
    uint64_t start_time = time_now_nanoseconds();
    CHECK(diff_base_create(&base, String{base_bytes.items, base_bytes.count}, nullptr) == DiffBaseResult::Ok);
    double base_time = milliseconds_since(start_time);
    Document document;
    CHECK(document_create(&document, String{document_bytes.items, document_bytes.count}, 0, nullptr));
    DocumentDiff diff;
    document_diff_create(&diff);
    document_diff_set_base(&diff, &document, DiffBaseKind::Present, base.hashes.count);

    Array<DiffHunk> computed_hunks = array_create<DiffHunk>(DOCUMENT_DIFF_HUNK_LIMIT);
    DocumentSnapshot snapshot;
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    start_time = time_now_nanoseconds();
    CHECK(document_diff_compute(&snapshot, &base, UINT64_MAX, &computed_hunks, nullptr) == DocumentDiffResult::Ok);
    double compute_time = milliseconds_since(start_time);
    arena_rewind(&arena, 0);
    diff.needs_compute = false;
    start_time = time_now_nanoseconds();
    CHECK(document_diff_set_hunks(&diff, &document, computed_hunks.items, computed_hunks.count, document.change_sequence));
    double install_time = milliseconds_since(start_time);
    bool is_right = diff.hunks.count == hunk_count;
    for (uint64_t index = 0; is_right && index < hunk_count; index++) {
        uint64_t line = index * changed_line_interval + changed_line_interval / 2;
        DiffHunk expected = {line, 1, line, 1};
        is_right = memcmp(&diff.hunks.items[index], &expected, sizeof(expected)) == 0;
    }
    CHECK(is_right);
    printf("%llu lines of %llu bytes, %llu hunks: diff_base_create %.2f ms, document_diff_compute %.2f ms, "
           "document_diff_set_hunks %.3f ms\n",
           (unsigned long long)line_count, (unsigned long long)BIG_LINE_SIZE, (unsigned long long)hunk_count, base_time,
           compute_time, install_time);

    uint64_t round_count = memory_is_guarded() ? 20 : 200;
    uint64_t random_state = 5;
    KeystrokeTimes anywhere_times = {};
    KeystrokeTimes first_line_times = {};
    KeystrokeTimes return_times = {};
    is_right = true;
    for (uint64_t round = 0; is_right && round < round_count; round++) {
        // An equal line between equal lines somewhere in the document, then the first line, which
        // has every hunk behind it, then Return at the end of the first line, which moves them all.
        uint64_t line = random_next(&random_state) % hunk_count * changed_line_interval + 1;
        is_right =
            keystroke_measure(&document, &diff, &base, line * BIG_LINE_SIZE + 12, string_literal("x"), hunk_count, &arena,
                              &anywhere_times) &&
            keystroke_measure(&document, &diff, &base, 12, string_literal("x"), hunk_count, &arena, &first_line_times) &&
            keystroke_measure(&document, &diff, &base, BIG_LINE_SIZE - 1, string_literal("\n"), hunk_count, &arena,
                              &return_times);
    }
    CHECK(is_right && arena.used_size == 0);
    CHECK(hunks_are_equal(diff.hunks.items, diff.hunks.count, computed_hunks.items, computed_hunks.count));
    keystroke_times_print("a character typed into a line anywhere", &anywhere_times, round_count);
    keystroke_times_print("a character typed into the first line", &first_line_times, round_count);
    keystroke_times_print("Return at the end of the first line", &return_times, round_count);
    // Gross bounds, far above what was measured: nothing here may grow with the document.
    CHECK(anywhere_times.follow_thread_time / round_count < 500 * 1000 &&
          anywhere_times.refine_thread_time / round_count < 500 * 1000);

    array_destroy(&computed_hunks);
    document_diff_destroy(&diff);
    document_destroy(&document);
    diff_base_destroy(&base);
    arena_destroy(&arena);
    array_destroy(&base_bytes);
    array_destroy(&document_bytes);
}

static void text_append(Array<uint8_t> *bytes, String content) {
    uint8_t *copy = array_append(bytes, content.size);
    ASSERT(copy != nullptr);
    if (content.size > 0) memcpy(copy, content.data, content.size);
}

// Ten lines, `line_count` lines "<word> <index>", ten more lines.
static void text_fill_block(Array<uint8_t> *bytes, const char *word, uint64_t line_count) {
    array_clear(bytes);
    for (uint64_t line = 0; line < 10; line++) text_append(bytes, string_literal("head\n"));
    for (uint64_t line = 0; line < line_count; line++) {
        char content[32];
        snprintf(content, sizeof(content), "%s %llu\n", word, (unsigned long long)line);
        text_append(bytes, string_from_c_string(content));
    }
    for (uint64_t line = 0; line < 10; line++) text_append(bytes, string_literal("tail\n"));
}

// A hunk with more lines than DOCUMENT_DIFF_REFINE_LINE_LIMIT on a side is left for compute.
static void test_refine_line_count_limit() {
    Array<uint8_t> base_bytes = array_create<uint8_t>(1 << 20);
    Array<uint8_t> document_bytes = array_create<uint8_t>(1 << 20);
    for (uint32_t kind = 0; kind < 4; kind++) {
        // Both sides at the limit; then the base, the document and both one line above it.
        uint64_t base_line_count = DOCUMENT_DIFF_REFINE_LINE_LIMIT + (kind == 1 || kind == 3 ? 1 : 0);
        uint64_t line_count = DOCUMENT_DIFF_REFINE_LINE_LIMIT + (kind == 2 || kind == 3 ? 1 : 0);
        text_fill_block(&base_bytes, "old", base_line_count);
        text_fill_block(&document_bytes, "new", line_count);
        Fixture fixture;
        fixture_open(&fixture, String{base_bytes.items, base_bytes.count},
                     String{document_bytes.items, document_bytes.count});
        DiffHunk whole = {10, base_line_count, 10, line_count};
        CHECK(fixture_has_hunks(&fixture, &whole, 1));

        // The sixth line of the block gets the text it has in the base.
        LineRange range = document_line_range(&fixture.document, 15);
        fixture_edit(&fixture, range.start_offset, 3, string_literal("old"));
        document_diff_follow(&fixture.diff, &fixture.document);
        CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, &whole, 1) &&
              fixture.diff.touched_range_count == 1);
        fixture.diff.needs_compute = false;
        uint64_t generation = fixture.diff.hunks_generation;
        uint64_t start_time = time_now_nanoseconds();
        CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, UINT64_MAX, &fixture.scratch));
        if (kind == 0)
            printf("refine of one hunk at DOCUMENT_DIFF_REFINE_LINE_LIMIT: %.3f ms\n", milliseconds_since(start_time));
        CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.touched_range_count == 0 && fixture.scratch.used_size == 0);
        if (kind == 0) {
            DiffHunk split[2] = {{10, 5, 10, 5}, {16, base_line_count - 6, 16, line_count - 6}};
            CHECK(fixture_has_hunks(&fixture, split, 2) && fixture.diff.hunks_generation > generation);
        } else {
            CHECK(fixture_has_hunks(&fixture, &whole, 1) && fixture.diff.hunks_generation == generation);
            CHECK(fixture.diff.needs_compute);
            CHECK(fixture_compute(&fixture) && fixture.diff.hunks.count == 2);
        }
        fixture_close(&fixture);
    }
    array_destroy(&base_bytes);
    array_destroy(&document_bytes);
}

static void text_append_long_line(Array<uint8_t> *bytes, uint8_t byte, uint64_t size) {
    uint8_t *line = array_append(bytes, size + 1);
    ASSERT(line != nullptr);
    memset(line, byte, size);
    line[size] = '\n';
}

// A hunk with more bytes than DOCUMENT_DIFF_REFINE_SIZE_LIMIT on a side is left for compute.
static void test_refine_size_limit() {
    Array<uint8_t> base_bytes = array_create<uint8_t>(2 << 20);
    Array<uint8_t> document_bytes = array_create<uint8_t>(2 << 20);
    for (uint32_t kind = 0; kind < 4; kind++) {
        // Two lines against two lines. Both sides exactly at the limit with their line
        // terminators; then the base, the document and both one byte above it.
        uint64_t first_line_size = DOCUMENT_DIFF_REFINE_SIZE_LIMIT / 2 - 2;
        uint64_t base_line_size = DOCUMENT_DIFF_REFINE_SIZE_LIMIT / 2 + (kind == 1 || kind == 3 ? 1 : 0);
        uint64_t line_size = DOCUMENT_DIFF_REFINE_SIZE_LIMIT / 2 + (kind == 2 || kind == 3 ? 1 : 0);
        array_clear(&base_bytes);
        array_clear(&document_bytes);
        text_append(&base_bytes, string_literal("first\n"));
        text_append(&document_bytes, string_literal("first\n"));
        text_append_long_line(&base_bytes, 'p', first_line_size);
        text_append_long_line(&base_bytes, 'q', base_line_size);
        text_append_long_line(&document_bytes, 'P', first_line_size);
        text_append_long_line(&document_bytes, 'Q', line_size);
        text_append(&base_bytes, string_literal("last\n"));
        text_append(&document_bytes, string_literal("last\n"));
        Fixture fixture;
        fixture_open(&fixture, String{base_bytes.items, base_bytes.count},
                     String{document_bytes.items, document_bytes.count});
        DiffHunk whole = {1, 2, 1, 2};
        CHECK(fixture_has_hunks(&fixture, &whole, 1));

        // The first of the two lines gets the text it has in the base.
        fixture_edit(&fixture, 6, first_line_size, String{base_bytes.items + 6, first_line_size});
        document_diff_follow(&fixture.diff, &fixture.document);
        fixture.diff.needs_compute = false;
        CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, UINT64_MAX, &fixture.scratch));
        CHECK(fixture_hunks_are_valid(&fixture) && fixture.diff.touched_range_count == 0);
        DiffHunk second_line = {2, 1, 2, 1};
        if (kind == 0) {
            CHECK(fixture_has_hunks(&fixture, &second_line, 1));
        } else {
            CHECK(fixture_has_hunks(&fixture, &whole, 1) && fixture.diff.needs_compute);
            CHECK(fixture_compute(&fixture) && fixture_has_hunks(&fixture, &second_line, 1));
        }
        fixture_close(&fixture);
    }
    array_destroy(&base_bytes);
    array_destroy(&document_bytes);
}

// Without enough scratch a hunk stays as coarse as it is until the next compute job.
static void test_refine_scratch_too_small() {
    Fixture fixture;
    String content = string_literal("a\nb\nc\nd\ne\nf\ng\n");
    fixture_open(&fixture, content, content);
    fixture_edit(&fixture, 2, 7, string_literal("B\nc\nd\nE"));
    document_diff_follow(&fixture.diff, &fixture.document);
    DiffHunk followed = {1, 4, 1, 4};
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, &followed, 1));

    Arena small_scratch = arena_create(64);
    ASSERT(arena_allocate(&small_scratch, small_scratch.reserved_size - 3, 1) != nullptr);
    uint64_t used_size = small_scratch.used_size;
    fixture.diff.needs_compute = false;
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 100, &small_scratch));
    CHECK(small_scratch.used_size == used_size && fixture.diff.needs_compute && fixture.diff.touched_range_count == 0);
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, &followed, 1));
    arena_destroy(&small_scratch);

    // Touched again, the same hunk is refined with the scratch it needs.
    fixture_edit(&fixture, 4, 1, string_literal("c"));
    document_diff_follow(&fixture.diff, &fixture.document);
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, 100, &fixture.scratch));
    DiffHunk refined[2] = {{1, 1, 1, 1}, {4, 1, 4, 1}};
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, refined, 2));
    fixture_close(&fixture);
}

static void text_append_numbered_lines(Array<uint8_t> *bytes, const char *word, uint64_t line_count) {
    for (uint64_t line = 0; line < line_count; line++) {
        char content[32];
        snprintf(content, sizeof(content), "%s %llu\n", word, (unsigned long long)line);
        text_append(bytes, string_from_c_string(content));
    }
}

// Hunks that no change has touched stay as they are, also when they are coarser than they could
// be and hunks around them vanish in the same call: of five hunks over lines that equal the base,
// the three that were typed into go.
static void test_refine_leaves_untouched_hunks() {
    Fixture fixture;
    Array<uint8_t> bytes = array_create<uint8_t>(1 << 10);
    text_append_numbered_lines(&bytes, "line", 60);
    fixture_open(&fixture, String{bytes.items, bytes.count}, String{bytes.items, bytes.count});
    DiffHunk coarse_hunks[5] = {{10, 2, 10, 2}, {20, 2, 20, 2}, {30, 2, 30, 2}, {40, 2, 40, 2}, {50, 2, 50, 2}};
    for (uint32_t kind = 0; kind < 4; kind++) {
        CHECK(document_diff_set_hunks(&fixture.diff, &fixture.document, coarse_hunks, 5, fixture.document.change_sequence));
        // Touched: the first two and the last; the first three; the first, the third and the fifth; all.
        bool is_touched[4][5] = {{true, true, false, false, true},
                                 {true, true, true, false, false},
                                 {true, false, true, false, true},
                                 {true, true, true, true, true}};
        DiffHunk expected_hunks[5];
        uint64_t expected_count = 0;
        for (uint32_t index = 0; index < 5; index++) {
            if (!is_touched[kind][index]) {
                expected_hunks[expected_count++] = coarse_hunks[index];
                continue;
            }
            uint64_t offset = document_line_range(&fixture.document, coarse_hunks[index].document_first_line).start_offset;
            fixture_edit(&fixture, offset, 0, string_literal("x"));
            fixture_edit(&fixture, offset, 1, String{});
        }
        document_diff_follow(&fixture.diff, &fixture.document);
        CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, coarse_hunks, 5));
        CHECK(fixture.diff.touched_range_count == 5 - expected_count);
        CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, UINT64_MAX, &fixture.scratch));
        CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, expected_hunks, expected_count));
    }
    fixture_close(&fixture);
    array_destroy(&bytes);
}

// A call looks at hunks until those it has looked at cost `line_limit`: hunks of every kind of
// cost in a row, and for each of them the largest limit that stops behind it.
static void test_refine_cost() {
    constexpr uint64_t HUNK_COUNT = 8;
    Array<uint8_t> base_bytes = array_create<uint8_t>(1 << 20);
    Array<uint8_t> document_bytes = array_create<uint8_t>(1 << 20);
    // One line against one; a few short lines; lines whose bytes count; so many lines that the
    // pairs count, below and above DOCUMENT_DIFF_REFINE_WORK_LIMIT; added lines; removed lines; a
    // hunk beyond the refine limits. Equal lines separate them.
    uint64_t base_line_counts[HUNK_COUNT] = {1, 16, 3, 100, 600, 0, 7, DOCUMENT_DIFF_REFINE_LINE_LIMIT + 1};
    uint64_t document_line_counts[HUNK_COUNT] = {1, 16, 3, 200, 700, 5, 0, 2};
    DiffHunk expected_hunks[HUNK_COUNT];
    uint64_t base_line = 0;
    uint64_t document_line = 0;
    for (uint64_t index = 0; index < HUNK_COUNT; index++) {
        text_append(&base_bytes, string_literal("same\n"));
        text_append(&document_bytes, string_literal("same\n"));
        base_line += 1;
        document_line += 1;
        expected_hunks[index] = {base_line, base_line_counts[index], document_line, document_line_counts[index]};
        if (index == 2) {
            for (uint64_t line = 0; line < 3; line++) {
                text_append_long_line(&base_bytes, 'p', 10);
                text_append_long_line(&document_bytes, 'P', 1000 + line);
            }
        } else {
            text_append_numbered_lines(&base_bytes, "old", base_line_counts[index]);
            text_append_numbered_lines(&document_bytes, "new", document_line_counts[index]);
        }
        base_line += base_line_counts[index];
        document_line += document_line_counts[index];
    }
    text_append(&base_bytes, string_literal("same\nlast"));
    text_append(&document_bytes, string_literal("same\nlast"));

    Fixture fixture;
    fixture_open(&fixture, String{base_bytes.items, base_bytes.count}, String{document_bytes.items, document_bytes.count});
    CHECK(fixture_hunks_are_valid(&fixture) && fixture_has_hunks(&fixture, expected_hunks, HUNK_COUNT));
    uint64_t line_count = document_line_count(&fixture.document);
    uint64_t costs[HUNK_COUNT];
    for (uint64_t index = 0; index < HUNK_COUNT; index++)
        costs[index] = model_refine_cost(&fixture.base_text, &fixture.document_text, expected_hunks[index]);
    CHECK(costs[0] == 2 && costs[1] == 16 + 16 + 0 + 4 && costs[2] == 3 + 3 + 11 + 0);
    CHECK(costs[3] == 100 + 200 + 5 + 312 && costs[4] == 600 + 700 + 21 + 4096 && costs[5] == 5 && costs[6] == 7);
    CHECK(costs[7] == DOCUMENT_DIFF_REFINE_LINE_LIMIT + 3);

    uint64_t cost_before = 0;
    for (uint64_t index = 0; index < HUNK_COUNT; index++) {
        // With one unit less than the hunks in front cost and one more, the call stops behind this
        // hunk; so it does with what they cost and this hunk.
        uint64_t line_limits[3] = {cost_before + 1, cost_before + costs[index], cost_before + costs[index] + 1};
        for (uint32_t kind = 0; kind < 3; kind++) {
            fixture.diff.touched_ranges[0] = {0, line_count};
            fixture.diff.touched_range_count = 1;
            bool is_left =
                document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, line_limits[kind], &fixture.scratch);
            uint64_t looked_count = index + (kind == 2 ? 2 : 1);
            bool is_right = fixture_has_hunks(&fixture, expected_hunks, HUNK_COUNT);
            if (looked_count > HUNK_COUNT) {
                is_right = is_right && !is_left && fixture.diff.touched_range_count == 0;
            } else {
                DiffHunk last_looked = expected_hunks[looked_count - 1];
                uint64_t end_line = last_looked.document_first_line + last_looked.document_line_count;
                is_right = is_right && is_left && fixture.diff.touched_range_count == 1 &&
                           fixture.diff.touched_ranges[0].first_line == end_line &&
                           fixture.diff.touched_ranges[0].line_count == line_count - end_line;
            }
            CHECK(is_right);
            if (!is_right) printf("test_refine_cost: hunk %llu kind %u\n", (unsigned long long)index, kind);
        }
        cost_before += costs[index];
    }

    // A touched range that ends where a hunk starts does not overlap it: the last hunk, which is
    // beyond the refine limits and would ask for a compute job, is not looked at.
    fixture.diff.touched_ranges[0] = {0, expected_hunks[HUNK_COUNT - 1].document_first_line};
    fixture.diff.touched_range_count = 1;
    fixture.diff.needs_compute = false;
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, UINT64_MAX, &fixture.scratch));
    CHECK(!fixture.diff.needs_compute && fixture_has_hunks(&fixture, expected_hunks, HUNK_COUNT));
    fixture.diff.touched_ranges[0] = {0, expected_hunks[HUNK_COUNT - 1].document_first_line + 1};
    fixture.diff.touched_range_count = 1;
    CHECK(!document_diff_refine(&fixture.diff, &fixture.document, &fixture.base, UINT64_MAX, &fixture.scratch));
    CHECK(fixture.diff.needs_compute && fixture_has_hunks(&fixture, expected_hunks, HUNK_COUNT));
    CHECK(fixture.scratch.used_size == 0);
    fixture_close(&fixture);
    array_destroy(&base_bytes);
    array_destroy(&document_bytes);
}

// The most expensive hunk refine takes on: DOCUMENT_DIFF_REFINE_LINE_LIMIT lines on both sides that
// fill DOCUMENT_DIFF_REFINE_SIZE_LIMIT exactly, and are two texts in random order, so that no line
// is rare and diff_lines uses up DOCUMENT_DIFF_REFINE_WORK_LIMIT.
static void test_refine_hunk_at_every_limit() {
    constexpr uint64_t LINE_COUNT = DOCUMENT_DIFF_REFINE_LINE_LIMIT;
    constexpr uint64_t LINE_SIZE = DOCUMENT_DIFF_REFINE_SIZE_LIMIT / DOCUMENT_DIFF_REFINE_LINE_LIMIT;
    ModelText base_text = {};
    ModelText original_text = {};
    ModelText document_text = {};
    model_text_create(&base_text);
    model_text_create(&original_text);
    model_text_create(&document_text);
    uint64_t random_state = 77;
    for (uint32_t side = 0; side < 2; side++) {
        Array<uint8_t> *bytes = side == 0 ? &base_text.bytes : &original_text.bytes;
        text_append(bytes, string_literal("first\n"));
        for (uint64_t line = 0; line < LINE_COUNT; line++) {
            // The two texts differ in their last byte: no hash is known before the whole line is read.
            text_append_long_line(bytes, 'q', LINE_SIZE - 1);
            bytes->items[bytes->count - 2] = (uint8_t)('a' + random_next(&random_state) % 2);
        }
        text_append(bytes, string_literal("last\n"));
    }
    // The first lines of the two differ, so that the edit below has an equal line to make.
    base_text.bytes.items[6 + LINE_SIZE - 2] = 'a';
    original_text.bytes.items[6 + LINE_SIZE - 2] = 'b';
    model_text_split_lines(&base_text);

    DiffBase base;
    Document document;
    DocumentDiff diff;
    CHECK(diff_base_create(&base, model_text_string(&base_text), nullptr) == DiffBaseResult::Ok);
    CHECK(document_create(&document, model_text_string(&original_text), 0, nullptr));
    document_diff_create(&diff);
    document_diff_set_base(&diff, &document, DiffBaseKind::Present, base.hashes.count);
    DiffHunk whole = {1, LINE_COUNT, 1, LINE_COUNT};
    CHECK(document_diff_set_hunks(&diff, &document, &whole, 1, document.change_sequence));
    Arena arena = arena_create(4ull << 20);
    Array<DiffHunk> expected_hunks = array_create<DiffHunk>(LINE_COUNT + 1);

    DocumentEdit edit = {6 + LINE_SIZE - 2, 1, string_literal("a")};
    CHECK(document_apply_edits(&document, &edit, 1, 0));
    document_diff_follow(&diff, &document);
    CHECK(hunks_are_equal(diff.hunks.items, diff.hunks.count, &whole, 1) && diff.touched_range_count == 1);
    diff.needs_compute = false;
    uint64_t start_time = time_now_nanoseconds();
    bool is_left = document_diff_refine(&diff, &document, &base, 1, &arena);
    double time = milliseconds_since(start_time);

    model_text_read_document(&document_text, &document);
    bool is_exact = diff_lines(base_text.hashes.items + 1, LINE_COUNT, document_text.hashes.items + 1, LINE_COUNT,
                               DOCUMENT_DIFF_REFINE_WORK_LIMIT, &arena, &expected_hunks, nullptr);
    for (uint64_t index = 0; index < expected_hunks.count; index++) {
        expected_hunks.items[index].base_first_line += 1;
        expected_hunks.items[index].document_first_line += 1;
    }
    printf("refine of one hunk at every refine limit, the work limit used up: %.3f ms, %llu hunks\n", time,
           (unsigned long long)diff.hunks.count);
    CHECK(!is_left && diff.touched_range_count == 0 && arena.used_size == 0);
    CHECK(!is_exact && diff.needs_compute);
    CHECK(hunks_describe_difference(diff.hunks.items, diff.hunks.count, &base_text, &document_text));
    CHECK(hunks_are_equal(diff.hunks.items, diff.hunks.count, expected_hunks.items, expected_hunks.count));
    CHECK(diff.hunks.count > 0 && diff.hunks.items[0].base_first_line > 1);

    array_destroy(&expected_hunks);
    arena_destroy(&arena);
    document_diff_destroy(&diff);
    document_destroy(&document);
    diff_base_destroy(&base);
    model_text_destroy(&base_text);
    model_text_destroy(&original_text);
    model_text_destroy(&document_text);
}

// A line of 64 MB inside a hunk is not hashed on the main loop thread: the hunk waits for compute.
static void test_huge_line() {
    uint64_t line_size = memory_is_guarded() ? 8ull << 20 : 64ull << 20;
    Array<uint8_t> bytes = array_create<uint8_t>(line_size + 64);
    text_append(&bytes, string_literal("first\n"));
    text_append_long_line(&bytes, 'q', line_size);
    text_append(&bytes, string_literal("last\n"));
    String content = {bytes.items, bytes.count};
    DiffBase base;
    Document document;
    DocumentDiff diff;
    CHECK(diff_base_create(&base, content, nullptr) == DiffBaseResult::Ok);
    CHECK(document_create(&document, content, 0, nullptr));
    document_diff_create(&diff);
    document_diff_set_base(&diff, &document, DiffBaseKind::Present, base.hashes.count);
    Array<DiffHunk> computed_hunks = array_create<DiffHunk>(16);
    Arena arena = arena_create(1 << 20);
    CHECK(document_diff_set_hunks(&diff, &document, nullptr, 0, document.change_sequence));

    // A character typed into the huge line and removed again. Hashing the line would show that
    // it is the base text again; the hunk stays because nothing has hashed it.
    DocumentEdit insertion = {6 + line_size / 2, 0, string_literal("x")};
    DocumentEdit removal = {6 + line_size / 2, 1, String{}};
    DiffHunk modified = {1, 1, 1, 1};
    uint64_t follow_time = 0;
    uint64_t refine_time = 0;
    for (uint32_t step = 0; step < 2; step++) {
        CHECK(document_apply_edits(&document, step == 0 ? &insertion : &removal, 1, step));
        diff.needs_compute = false;
        uint64_t start_time = time_now_nanoseconds();
        document_diff_follow(&diff, &document);
        uint64_t followed_time = time_now_nanoseconds();
        bool is_left = document_diff_refine(&diff, &document, &base, UINT64_MAX, &arena);
        refine_time += time_now_nanoseconds() - followed_time;
        follow_time += followed_time - start_time;
        CHECK(!is_left && diff.touched_range_count == 0 && diff.needs_compute);
        CHECK(hunks_are_equal(diff.hunks.items, diff.hunks.count, &modified, 1));
    }
    printf("a line of %llu MB typed into: follow %.2f us, refine %.2f us\n", (unsigned long long)(line_size >> 20),
           (double)follow_time / 2e3, (double)refine_time / 2e3);

    // The job is where the line is hashed.
    DocumentSnapshot snapshot;
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    CHECK(document_diff_compute(&snapshot, &base, UINT64_MAX, &computed_hunks, nullptr) == DocumentDiffResult::Ok);
    CHECK(document_diff_set_hunks(&diff, &document, computed_hunks.items, computed_hunks.count, snapshot.change_sequence));
    CHECK(diff.has_hunks && diff.hunks.count == 0);
    arena_rewind(&arena, 0);

    // A short line in place of the huge one: the document side is small, the base side is not.
    DocumentEdit replacement = {6, line_size, string_literal("short")};
    CHECK(document_apply_edits(&document, &replacement, 1, 2));
    diff.needs_compute = false;
    document_diff_follow(&diff, &document);
    CHECK(!document_diff_refine(&diff, &document, &base, UINT64_MAX, &arena));
    CHECK(hunks_are_equal(diff.hunks.items, diff.hunks.count, &modified, 1) && diff.needs_compute);

    arena_destroy(&arena);
    array_destroy(&computed_hunks);
    document_diff_destroy(&diff);
    document_destroy(&document);
    diff_base_destroy(&base);
    array_destroy(&bytes);
}

// Texts of nothing but newlines: DOCUMENT_DIFF_LINE_LIMIT lines are compared, one more is refused.
static void test_line_limit() {
    Array<uint8_t> bytes = array_create<uint8_t>(DOCUMENT_DIFF_LINE_LIMIT);
    memset(array_append(&bytes, DOCUMENT_DIFF_LINE_LIMIT), '\n', DOCUMENT_DIFF_LINE_LIMIT);
    String limit_content = {bytes.items, DOCUMENT_DIFF_LINE_LIMIT - 1};
    String long_content = {bytes.items, DOCUMENT_DIFF_LINE_LIMIT};

    DiffBase base;
    memset(&base, 0xff, sizeof(base));
    JobControl control = {};
    CHECK(diff_base_create(&base, long_content, &control) == DiffBaseResult::TooManyLines);
    CHECK(is_all_zero(&base, sizeof(base)));
    CHECK(diff_base_create(&base, limit_content, nullptr) == DiffBaseResult::Ok);
    CHECK(document_line_count(&base.document) == DOCUMENT_DIFF_LINE_LIMIT &&
          base.hashes.count == DOCUMENT_DIFF_LINE_LIMIT - 1);

    Arena arena = arena_create(1 << 20);
    Array<DiffHunk> hunks = array_create<DiffHunk>(16);
    *array_append(&hunks) = {1, 2, 3, 4};
    Document document;
    DocumentSnapshot snapshot;
    CHECK(document_create(&document, long_content, 0, nullptr));
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    CHECK(document_diff_compute(&snapshot, &base, UINT64_MAX, &hunks, nullptr) == DocumentDiffResult::TooManyLines);
    CHECK(hunks.count == 1 && hunks.items[0].document_line_count == 4);

    // One line less is the most that is compared: the last line was removed from the base.
    DocumentEdit removal = {0, 1, String{}};
    CHECK(document_apply_edits(&document, &removal, 1, 0));
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    CHECK(document_diff_compute(&snapshot, &base, UINT64_MAX, &hunks, nullptr) == DocumentDiffResult::Ok);
    CHECK(hunks.count == 1);
    CHECK(document_apply_edits(&document, &removal, 1, 0));
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    CHECK(document_diff_compute(&snapshot, &base, UINT64_MAX, &hunks, nullptr) == DocumentDiffResult::Ok);
    DiffHunk removed = {DOCUMENT_DIFF_LINE_LIMIT - 2, 1, DOCUMENT_DIFF_LINE_LIMIT - 2, 0};
    CHECK(hunks.count == 2 && memcmp(&hunks.items[1], &removed, sizeof(removed)) == 0);

    // The diff of a document above the limit keeps following; only the job refuses.
    DocumentDiff diff;
    document_diff_create(&diff);
    document_diff_set_base(&diff, &document, DiffBaseKind::Present, base.hashes.count);
    CHECK(document_diff_set_hunks(&diff, &document, &removed, 1, document.change_sequence));
    DocumentEdit insertion = {0, 0, string_literal("\n\n\n")};
    CHECK(document_apply_edits(&document, &insertion, 1, 1));
    document_diff_follow(&diff, &document);
    DiffHunk followed[2] = {{0, 1, 0, 4}, {DOCUMENT_DIFF_LINE_LIMIT - 2, 1, DOCUMENT_DIFF_LINE_LIMIT + 1, 0}};
    CHECK(diff.has_hunks && hunks_are_equal(diff.hunks.items, diff.hunks.count, followed, 2));
    CHECK(!document_diff_refine(&diff, &document, &base, UINT64_MAX, &arena));
    DiffHunk refined[2] = {{1, 0, 1, 3}, {DOCUMENT_DIFF_LINE_LIMIT - 2, 1, DOCUMENT_DIFF_LINE_LIMIT + 1, 0}};
    CHECK(diff.has_hunks && hunks_are_equal(diff.hunks.items, diff.hunks.count, refined, 2));
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    hunks.count = 1;
    CHECK(document_diff_compute(&snapshot, &base, UINT64_MAX, &hunks, nullptr) == DocumentDiffResult::TooManyLines);
    CHECK(hunks.count == 1);

    document_diff_destroy(&diff);
    document_destroy(&document);
    array_destroy(&hunks);
    arena_destroy(&arena);
    diff_base_destroy(&base);
    array_destroy(&bytes);
}

// Changes that keep jumping between the two ends of a document with many hunks are the one kind
// that follow cannot apply cheaply: beyond DOCUMENT_DIFF_FOLLOW_WORK_LIMIT the hunks are dropped.
static void test_follow_work_limit() {
    constexpr uint64_t HUNK_COUNT = 600000;
    constexpr uint64_t LINE_COUNT = 1300000;
    Array<uint8_t> bytes = array_create<uint8_t>(LINE_COUNT);
    memset(array_append(&bytes, LINE_COUNT), '\n', LINE_COUNT);
    Array<DiffHunk> hunks = array_create<DiffHunk>(DOCUMENT_DIFF_HUNK_LIMIT);
    Array<DiffHunk> expected_hunks = array_create<DiffHunk>(DOCUMENT_DIFF_HUNK_LIMIT);
    for (uint64_t index = 0; index < HUNK_COUNT; index++) *array_append(&hunks) = {index * 2, 1, index * 2, 1};
    DocumentDiff diff;
    document_diff_create(&diff);

    for (uint32_t kind = 0; kind < 4; kind++) {
        // 12 changes stay within the limit, 16 do not; through follow, then through set_hunks.
        uint64_t change_count = kind % 2 == 0 ? 12 : 16;
        Document document;
        CHECK(document_create(&document, String{bytes.items, bytes.count}, 0, nullptr));
        document_diff_set_base(&diff, &document, DiffBaseKind::Present, UINT64_MAX);
        if (kind < 2) CHECK(document_diff_set_hunks(&diff, &document, hunks.items, hunks.count, 0));
        for (uint64_t change = 0; change < change_count; change++) {
            DocumentEdit edit = {change % 2 == 0 ? 0 : document.size, 0, string_literal("\n")};
            CHECK(document_apply_edits(&document, &edit, 1, change));
        }
        const DocumentChange *changes;
        uint64_t changes_since_count;
        CHECK(document_changes_since(&document, 0, &changes, &changes_since_count) && changes_since_count == change_count);
        array_clear(&expected_hunks);
        memcpy(array_append(&expected_hunks, HUNK_COUNT), hunks.items, HUNK_COUNT * sizeof(DiffHunk));
        for (uint64_t change = 0; change < change_count; change++) {
            CHECK(diff_hunks_apply_change(&expected_hunks, changes[change].first_line, changes[change].removed_newline_count,
                                          changes[change].inserted_newline_count));
        }
        model_keep_diffed_lines(&expected_hunks, UINT64_MAX, document_diffed_line_count(&document));

        uint64_t generation = diff.hunks_generation;
        diff.needs_compute = false;
        uint64_t start_time = time_now_nanoseconds();
        bool is_applied;
        if (kind < 2) {
            document_diff_follow(&diff, &document);
            is_applied = diff.has_hunks;
        } else {
            is_applied = document_diff_set_hunks(&diff, &document, hunks.items, hunks.count, 0);
        }
        double time = milliseconds_since(start_time);
        printf("%llu changes at alternating ends of %llu hunks: %s in %.2f ms\n", (unsigned long long)change_count,
               (unsigned long long)HUNK_COUNT, is_applied ? "applied" : "refused", time);
        CHECK(is_applied == (change_count == 12));
        CHECK(diff.hunks.capacity == DOCUMENT_DIFF_HUNK_LIMIT && diff.staged_hunks.capacity == DOCUMENT_DIFF_HUNK_LIMIT);
        CHECK(diff.staged_hunks.count == 0 && diff.needs_compute);
        if (is_applied) {
            CHECK(diff.has_hunks &&
                  hunks_are_equal(diff.hunks.items, diff.hunks.count, expected_hunks.items, expected_hunks.count));
            CHECK(diff.followed_change_sequence == document.change_sequence && diff.hunks_generation > generation);
        } else {
            CHECK(!diff.has_hunks && diff.hunks.count == 0 && diff.touched_range_count == 0);
            if (kind < 2)
                CHECK(diff.followed_change_sequence == document.change_sequence && diff.hunks_generation > generation);
            if (kind >= 2) CHECK(diff.followed_change_sequence == 0 && diff.hunks_generation == generation);
        }
        document_destroy(&document);
    }
    document_diff_destroy(&diff);
    array_destroy(&hunks);
    array_destroy(&expected_hunks);
    array_destroy(&bytes);
}

// A thread that asks a job to stop once the job has reported a given amount of work.
struct Canceller {
    JobControl *control;
    uint64_t wanted_done_size;
    std::atomic<bool> is_job_finished;
    std::atomic<uint64_t> cancel_time;
    pthread_t job_thread;                          // the thread that started the canceller and runs the job
    std::atomic<uint64_t> cancel_job_thread_time;  // the processor time of the job's thread at the request
    double processor_milliseconds;                 // of the job's thread between the request and canceller_finish
};

static void *canceller_run(void *argument) {
    Canceller *canceller = (Canceller *)argument;
    while (canceller->control->done_size.load() < canceller->wanted_done_size && !canceller->is_job_finished.load())
        usleep(20);
    canceller->cancel_time.store(time_now_nanoseconds());
    canceller->cancel_job_thread_time.store(test_thread_time_nanoseconds_of(canceller->job_thread));
    canceller->control->is_cancel_requested.store(true);
    return nullptr;
}

static void canceller_start(Canceller *canceller, JobControl *control, uint64_t wanted_done_size, pthread_t *thread) {
    canceller->control = control;
    canceller->wanted_done_size = wanted_done_size;
    canceller->is_job_finished.store(false);
    canceller->cancel_time.store(0);
    canceller->job_thread = pthread_self();
    canceller->cancel_job_thread_time.store(0);
    canceller->processor_milliseconds = 0.0;
    ASSERT(pthread_create(thread, nullptr, canceller_run, canceller) == 0);
}

// Returns the milliseconds between the request and now, when the job has returned, for printing.
// What a CHECK judges is canceller->processor_milliseconds: the work the job still did.
static double canceller_finish(Canceller *canceller, pthread_t thread) {
    uint64_t finish_time = time_now_nanoseconds();
    uint64_t finish_thread_time = test_thread_time_nanoseconds_of(pthread_self());
    canceller->is_job_finished.store(true);
    pthread_join(thread, nullptr);
    uint64_t cancel_time = canceller->cancel_time.load();
    uint64_t cancel_thread_time = canceller->cancel_job_thread_time.load();
    canceller->processor_milliseconds =
        finish_thread_time > cancel_thread_time ? (double)(finish_thread_time - cancel_thread_time) / 1e6 : 0;
    return finish_time > cancel_time ? (double)(finish_time - cancel_time) / 1e6 : 0;
}

static void test_cancellation() {
    // Requested before the job starts: a small text, which no step of the work divides, and a large one.
    uint64_t text_size = memory_is_guarded() ? 32ull << 20 : 256ull << 20;
    Array<uint8_t> bytes = array_create<uint8_t>(text_size);
    big_text_fill(&bytes, text_size / BIG_LINE_SIZE, 0);
    String content = {bytes.items, bytes.count};
    DiffBase base;
    for (uint32_t kind = 0; kind < 2; kind++) {
        JobControl control = {};
        control.is_cancel_requested.store(true);
        memset(&base, 0xff, sizeof(base));
        CHECK(diff_base_create(&base, kind == 0 ? string_literal("a\nb\n") : content, &control) ==
              DiffBaseResult::Cancelled);
        CHECK(is_all_zero(&base, sizeof(base)));
    }

    // Requested while the newlines are counted, and while the lines are hashed. On a machine that
    // is busy enough the request can come when the job is done: then it is tried again, for as long
    // as a busy machine can keep the thread that asks from running.
    for (uint32_t kind = 0; kind < 2; kind++) {
        bool is_cancelled = false;
        uint64_t attempts_start_time = time_now_nanoseconds();
        while (!is_cancelled && milliseconds_since(attempts_start_time) < TEST_PATIENCE_SECONDS * 1e3) {
            JobControl control = {};
            Canceller canceller;
            pthread_t thread;
            canceller_start(&canceller, &control, kind == 0 ? 1 : content.size + 1, &thread);
            DiffBaseResult result = diff_base_create(&base, content, &control);
            double delay = canceller_finish(&canceller, thread);
            is_cancelled = result == DiffBaseResult::Cancelled;
            if (!is_cancelled) {
                CHECK(result == DiffBaseResult::Ok);
                diff_base_destroy(&base);
                continue;
            }
            CHECK(is_all_zero(&base, sizeof(base)) && control.done_size.load() < control.total_size.load());
            printf("diff_base_create returned %.3f ms after the request to cancel, %llu of %llu MB done\n", delay,
                   (unsigned long long)(control.done_size.load() >> 20),
                   (unsigned long long)(control.total_size.load() >> 20));
            CHECK(canceller.processor_milliseconds < 1000);
        }
        CHECK(is_cancelled);
    }

    // Two texts of random lines from a few words: without a work limit diff_lines would compare
    // them for minutes.
    constexpr uint64_t LINE_COUNT = 200000;
    Array<uint8_t> base_bytes = array_create<uint8_t>(LINE_COUNT * 16);
    Array<uint8_t> document_bytes = array_create<uint8_t>(LINE_COUNT * 16);
    uint64_t random_state = 99;
    text_append_random_lines(&base_bytes, LINE_COUNT, 64, &random_state);
    text_append_random_lines(&document_bytes, LINE_COUNT, 64, &random_state);
    Document document;
    DocumentSnapshot snapshot;
    Arena arena = arena_create(1 << 20);
    Array<DiffHunk> hunks = array_create<DiffHunk>(DOCUMENT_DIFF_HUNK_LIMIT);
    *array_append(&hunks) = {1, 2, 3, 4};
    CHECK(diff_base_create(&base, String{base_bytes.items, base_bytes.count}, nullptr) == DiffBaseResult::Ok);
    CHECK(document_create(&document, String{document_bytes.items, document_bytes.count}, 0, nullptr));
    CHECK(document_snapshot_create(&snapshot, &document, &arena));
    for (uint32_t kind = 0; kind < 2; kind++) {
        // Requested before the job starts, and when all lines are hashed and diff_lines runs.
        JobControl control = {};
        Canceller canceller;
        pthread_t thread;
        canceller_start(&canceller, &control, kind == 0 ? 0 : snapshot.size, &thread);
        DocumentDiffResult result = document_diff_compute(&snapshot, &base, UINT64_MAX, &hunks, &control);
        double delay = canceller_finish(&canceller, thread);
        CHECK(result == DocumentDiffResult::Cancelled);
        CHECK(hunks.count == 1 && hunks.items[0].document_line_count == 4);
        if (kind == 1) {
            CHECK(control.done_size.load() == snapshot.size && control.total_size.load() == snapshot.size);
            printf("document_diff_compute returned %.3f ms after the request to cancel\n", delay);
            CHECK(canceller.processor_milliseconds < 1000);
        }
    }
    // The same job with a work limit ends by itself with hunks that are coarse and correct.
    CHECK(document_diff_compute(&snapshot, &base, 1000, &hunks, nullptr) == DocumentDiffResult::Coarse);
    CHECK(hunks.count >= 2);

    array_destroy(&hunks);
    arena_destroy(&arena);
    document_destroy(&document);
    diff_base_destroy(&base);
    array_destroy(&base_bytes);
    array_destroy(&document_bytes);
    array_destroy(&bytes);
}

int32_t main() {
    line_hash_set_secret(0x5eed5eed5eed5eedull);
    test_base_create();
    test_create_and_destroy();
    test_set_base();
    test_absent_base_refused_hunk();
    test_compute_and_set_hunks();
    test_typed_character_removed_again();
    test_return_at_line_end();
    test_refine_line_limit();
    test_absent_and_no_base();
    test_old_compute_result();
    test_take_hunks();
    test_refine_line_count_limit();
    test_refine_size_limit();
    test_refine_scratch_too_small();
    test_refine_leaves_untouched_hunks();
    test_refine_cost();
    test_refine_hunk_at_every_limit();
    test_follow_against_one_by_one();
    test_random_operations();
    test_follow_work_limit();
    test_cancellation();
    test_many_edits_in_one_call();
    test_huge_line();
    test_line_limit();
    test_big_document(1000, 10);
    test_big_document(1000000, 100);
    test_big_document(memory_is_guarded() ? 250000 : 2500000, memory_is_guarded() ? 25 : 250);
    return test_finish("app_document_diff");
}
