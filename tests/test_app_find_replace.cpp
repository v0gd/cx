#include <cstdio>

#include "app/find_replace.h"
#include "base/string.h"
#include "test.h"

// find_replace_plan_create against a model: the text as a flat byte array, the matches found by
// the simplest loop, every match replaced one by one.

static Arena arena;
static uint64_t random_state;

static uint64_t random_next() {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

static uint64_t random_below(uint64_t limit) {
    return random_next() % limit;
}

static uint8_t fold(uint8_t byte, bool is_case_sensitive) {
    return !is_case_sensitive && byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + 32) : byte;
}

static bool is_word_byte(uint8_t byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '_';
}

// The texts of these tests are ASCII, so a byte is a code point.
static bool model_matches_at(String text, String pattern, SearchOptions options, uint64_t offset) {
    if (pattern.size == 0 || pattern.size > text.size - offset) return false;
    for (uint64_t index = 0; index < pattern.size; index += 1) {
        if (fold(text.data[offset + index], options.is_case_sensitive) !=
            fold(pattern.data[index], options.is_case_sensitive))
            return false;
    }
    if (!options.is_whole_word) return true;
    uint64_t end_offset = offset + pattern.size;
    if (is_word_byte(pattern.data[0]) && offset > 0 && is_word_byte(text.data[offset - 1])) return false;
    if (is_word_byte(pattern.data[pattern.size - 1]) && end_offset < text.size && is_word_byte(text.data[end_offset]))
        return false;
    return true;
}

struct Model {
    uint64_t match_count;
    uint64_t gap_counts[65];   // by the number of bits of the gap size
    uint64_t gap_sizes[65];
    String replaced;           // the text with every match replaced
};

static uint32_t bit_count(uint64_t value) {
    uint32_t count = 0;
    while (value > 0) {
        count += 1;
        value >>= 1;
    }
    return count;
}

static void model_create(Model *model, String text, String pattern, String replacement, SearchOptions options) {
    *model = {};
    uint64_t capacity = text.size + (pattern.size > 0 ? text.size / pattern.size + 1 : 0) * replacement.size + 1;
    uint8_t *bytes = arena_allocate(&arena, capacity, 1);
    CHECK(bytes != nullptr);
    uint64_t size = 0;
    uint64_t offset = 0;
    uint64_t previous_end_offset = 0;
    while (offset < text.size) {
        if (!model_matches_at(text, pattern, options, offset)) {
            bytes[size] = text.data[offset];
            size += 1;
            offset += 1;
            continue;
        }
        if (model->match_count > 0) {
            uint64_t gap_size = offset - previous_end_offset;
            model->gap_counts[bit_count(gap_size)] += 1;
            model->gap_sizes[bit_count(gap_size)] += gap_size;
        }
        model->match_count += 1;
        if (replacement.size > 0) memcpy(bytes + size, replacement.data, replacement.size);
        size += replacement.size;
        offset += pattern.size;
        previous_end_offset = offset;
    }
    model->replaced = {bytes, size};
}

// Checks a plan that was made for `text`, which the snapshot holds, and returns its result.
static FindReplaceResult check_plan(const Document *document, String text, String pattern, String replacement,
                                    SearchOptions options, uint64_t added_room, FindReplacePlan *plan) {
    uint64_t used_size = arena.used_size;
    FindReplaceRequest request = {};
    CHECK(document_snapshot_create(&request.snapshot, document, &arena));
    request.pattern = pattern;
    request.replacement = replacement;
    request.options = options;
    request.added_room = added_room;
    uint64_t used_size_before_plan = arena.used_size;
    JobControl control = {};
    FindReplaceResult result = find_replace_plan_create(plan, &request, &arena, &control);
    uint64_t used_size_after_plan = arena.used_size;
    Model model;
    model_create(&model, text, pattern, replacement, options);
    CHECK(plan->match_count == model.match_count);
    if (result != FindReplaceResult::Ok) {
        CHECK(plan->edits == nullptr && plan->edit_count == 0);
        CHECK(used_size_after_plan == used_size_before_plan);
        arena_rewind(&arena, used_size);
        return result;
    }
    CHECK(control.done_size.load() == 2 * text.size && control.total_size.load() == 2 * text.size);

    // The smallest gap size that leaves few enough edits, and the text it takes.
    uint64_t edit_count_limit = model.match_count;
    uint64_t text_size = model.match_count * replacement.size;
    uint32_t joined_bucket_count = 0;
    while (edit_count_limit > FIND_REPLACE_EDIT_LIMIT) {
        edit_count_limit -= model.gap_counts[joined_bucket_count];
        text_size += model.gap_sizes[joined_bucket_count];
        joined_bucket_count += 1;
    }
    CHECK(plan->joined_gap_size == (joined_bucket_count == 0 ? 0 : 1ull << (joined_bucket_count - 1)));
    CHECK(plan->text_size == text_size && text_size <= FIND_REPLACE_TEXT_SIZE_LIMIT && text_size <= added_room);
    CHECK(plan->edit_count >= 1 && plan->edit_count <= edit_count_limit + text_size / (FIND_REPLACE_EDIT_TEXT_SIZE / 2) + 1);
    CHECK(plan->edit_count <= FIND_REPLACE_EDIT_CAPACITY);
    if (text_size <= FIND_REPLACE_EDIT_TEXT_SIZE) CHECK(plan->edit_count == edit_count_limit || joined_bucket_count > 0);

    // The edits, applied to the flat text, give the model's text.
    uint8_t *bytes = arena_allocate(&arena, model.replaced.size + 1, 1);
    uint64_t size = 0;
    uint64_t offset = 0;
    uint64_t inserted_size = 0;
    bool is_valid = bytes != nullptr;
    for (uint32_t index = 0; index < plan->edit_count && is_valid; index += 1) {
        const DocumentEdit *edit = &plan->edits[index];
        is_valid = edit->offset >= offset && edit->removed_size >= pattern.size &&
                   edit->removed_size <= text.size - edit->offset && edit->inserted.size <= FIND_REPLACE_EDIT_TEXT_SIZE &&
                   size + (edit->offset - offset) + edit->inserted.size <= model.replaced.size;
        if (!is_valid) break;
        memcpy(bytes + size, text.data + offset, edit->offset - offset);
        size += edit->offset - offset;
        if (edit->inserted.size > 0) memcpy(bytes + size, edit->inserted.data, edit->inserted.size);
        size += edit->inserted.size;
        inserted_size += edit->inserted.size;
        offset = edit->offset + edit->removed_size;
    }
    CHECK(is_valid);
    if (is_valid) {
        CHECK(size + (text.size - offset) == model.replaced.size);
        if (size + (text.size - offset) == model.replaced.size) {
            memcpy(bytes + size, text.data + offset, text.size - offset);
            CHECK(memcmp(bytes, model.replaced.data, model.replaced.size) == 0);
        }
        CHECK(inserted_size <= text_size);
    }
    arena_rewind(&arena, used_size);
    return result;
}

static FindReplaceResult check_text(String text, String pattern, String replacement, SearchOptions options) {
    Document document;
    CHECK(document_create(&document, text, 0, nullptr));
    FindReplacePlan plan;
    FindReplaceResult result = check_plan(&document, text, pattern, replacement, options, UINT64_MAX, &plan);
    document_destroy(&document);
    return result;
}

static void test_small() {
    SearchOptions exact = {true, false};
    SearchOptions folded = {false, false};
    SearchOptions words = {false, true};
    CHECK(check_text(string_literal(""), string_literal("a"), string_literal("b"), exact) == FindReplaceResult::NoMatches);
    CHECK(check_text(string_literal("abc"), string_literal(""), string_literal("b"), exact) == FindReplaceResult::NoMatches);
    CHECK(check_text(string_literal("abc"), string_literal("x"), string_literal("b"), exact) ==
          FindReplaceResult::NoMatches);
    CHECK(check_text(string_literal("abc"), string_literal("abc"), {}, exact) == FindReplaceResult::Ok);
    CHECK(check_text(string_literal("aaaaa"), string_literal("aa"), string_literal("aaa"), exact) == FindReplaceResult::Ok);
    CHECK(check_text(string_literal("An ant and AN ANT"), string_literal("an"), string_literal("the"), folded) ==
          FindReplaceResult::Ok);
    CHECK(check_text(string_literal("An ant and AN ANT"), string_literal("an"), string_literal("the"), words) ==
          FindReplaceResult::Ok);
    CHECK(check_text(string_literal("An ant and AN ANT"), string_literal("an"), string_literal("the"), exact) ==
          FindReplaceResult::Ok);

    // Without room in the added store, and with an arena that is too small.
    String text = string_literal("one two one two one");
    Document document;
    CHECK(document_create(&document, text, 0, nullptr));
    FindReplacePlan plan;
    CHECK(check_plan(&document, text, string_literal("one"), string_literal("three"), exact, 15, &plan) ==
          FindReplaceResult::Ok);
    CHECK(check_plan(&document, text, string_literal("one"), string_literal("three"), exact, 14, &plan) ==
          FindReplaceResult::NoRoomInDocument);
    CHECK(plan.match_count == 3 && plan.text_size == 15 && plan.joined_gap_size == 0);
    Arena small = arena_create(256);
    FindReplaceRequest request = {};
    CHECK(document_snapshot_create(&request.snapshot, &document, &small));
    request.pattern = string_literal("o");
    // An arena has whole pages.
    uint8_t long_replacement[8192];
    memset(long_replacement, 'x', sizeof(long_replacement));
    request.replacement = {long_replacement, sizeof(long_replacement)};
    request.options = exact;
    request.added_room = UINT64_MAX;
    uint64_t used_size = small.used_size;
    CHECK(find_replace_plan_create(&plan, &request, &small, nullptr) == FindReplaceResult::ArenaFull);
    CHECK(small.used_size == used_size && plan.edits == nullptr && plan.match_count == 5 && plan.text_size == 5 * 8192);
    CHECK(small.reserved_size < 5 * 8192);
    request.replacement = string_literal("0");
    CHECK(find_replace_plan_create(&plan, &request, &small, nullptr) == FindReplaceResult::Ok && plan.edit_count == 5);
    arena_rewind(&small, used_size);
    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(find_replace_plan_create(&plan, &request, &small, &control) == FindReplaceResult::Cancelled);
    CHECK(small.used_size == used_size && plan.edits == nullptr);
    arena_destroy(&small);
    document_destroy(&document);
}

// A text of `size` bytes: words of the letters "ab" and "AB" with spaces, newlines and underscores.
static String random_text(uint64_t size, uint64_t word_size_limit) {
    uint8_t *bytes = arena_allocate(&arena, size + 1, 1);
    CHECK(bytes != nullptr);
    const char letters[] = "aabbABab_";
    uint64_t offset = 0;
    while (offset < size) {
        uint64_t word_size = 1 + random_below(word_size_limit);
        for (uint64_t index = 0; index < word_size && offset < size; index += 1) {
            bytes[offset] = (uint8_t)letters[random_below(sizeof(letters) - 1)];
            offset += 1;
        }
        if (offset < size) {
            bytes[offset] = random_below(8) == 0 ? '\n' : ' ';
            offset += 1;
        }
    }
    return {bytes, size};
}

static void test_random() {
    const char *patterns[] = {"a", "ab", "aB", "b_", " ", "\n", "abab", "a b", "ba"};
    const char *replacements[] = {"", "x", "ab", "abab", "a longer text than the pattern is\n"};
    uint64_t round_count = memory_is_guarded() ? 30 : 300;
    for (uint64_t round = 0; round < round_count; round += 1) {
        random_state = 0x9E3779B97F4A7C15ull + round;
        uint64_t used_size = arena.used_size;
        // Every fourth text has enough matches for edits to be joined.
        uint64_t size = round % 4 == 0 ? 60000 + random_below(200000) : random_below(3000);
        String text = random_text(size, 1 + random_below(12));
        Document document;
        CHECK(document_create(&document, text, 0, nullptr));
        // Pieces: the snapshot is read across their borders. Each edit puts back the bytes it removes.
        for (uint32_t index = 0; index < 40 && text.size > 0; index += 1) {
            uint64_t offset = random_below(text.size);
            uint64_t edit_size = minimum<uint64_t>(1 + random_below(4), text.size - offset);
            DocumentEdit edit = {offset, edit_size, {text.data + offset, edit_size}};
            CHECK(document_apply_edits(&document, &edit, 1, index));
        }
        SearchOptions options = {random_below(2) == 0, random_below(3) == 0};
        String pattern = string_from_c_string(patterns[random_below(9)]);
        String replacement = string_from_c_string(replacements[random_below(5)]);
        FindReplacePlan plan;
        check_plan(&document, text, pattern, replacement, options, UINT64_MAX, &plan);
        document_destroy(&document);
        arena_rewind(&arena, used_size);
    }
}

// Many matches at equal distances are joined into one run, which is cut where the text of an edit
// would grow beyond FIND_REPLACE_EDIT_TEXT_SIZE.
static void test_joined_runs() {
    uint64_t used_size = arena.used_size;
    uint64_t size = memory_is_guarded() ? 3ull << 20 : 12ull << 20;
    uint8_t *bytes = arena_allocate(&arena, size, 1);
    CHECK(bytes != nullptr);
    for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = offset % 4 == 0 ? 'a' : '.';
    String text = {bytes, size};
    Document document;
    CHECK(document_create(&document, text, 0, nullptr));
    SearchOptions options = {true, false};
    FindReplacePlan plan;
    CHECK(check_plan(&document, text, string_literal("a"), string_literal("b"), options, UINT64_MAX, &plan) ==
          FindReplaceResult::Ok);
    CHECK(plan.match_count == size / 4 && plan.joined_gap_size == 4 && plan.text_size == size - 3);
    // An edit ends where its text would pass the limit, and the gap behind it stays in the document.
    CHECK(plan.edit_count == size / FIND_REPLACE_EDIT_TEXT_SIZE);
    CHECK(check_plan(&document, text, string_literal("a"), {}, options, UINT64_MAX, &plan) == FindReplaceResult::Ok);
    CHECK(plan.text_size == size / 4 * 3 - 3);
    CHECK(check_plan(&document, text, string_literal("a"), {}, options, size / 4 * 3 - 4, &plan) ==
          FindReplaceResult::NoRoomInDocument);

    // Two sizes of gaps: the smaller ones are joined and the larger ones are not.
    uint64_t offset = 0;
    uint64_t match_count = 0;
    memset(bytes, '.', size);
    while (offset + 300 < size && match_count < 40000) {
        bytes[offset] = 'a';
        offset += match_count % 3 == 2 ? 290 : 3;
        match_count += 1;
    }
    document_destroy(&document);
    CHECK(document_create(&document, text, 0, nullptr));
    CHECK(check_plan(&document, text, string_literal("a"), string_literal("long"), options, UINT64_MAX, &plan) ==
          FindReplaceResult::Ok);
    CHECK(plan.match_count == match_count && plan.joined_gap_size == 4 && plan.edit_count == (match_count + 2) / 3);
    document_destroy(&document);
    arena_rewind(&arena, used_size);
}

// A pattern at the size limit of the search, which no field of the strip can hold.
static void test_longest_pattern() {
    uint64_t used_size = arena.used_size;
    uint64_t size = memory_is_guarded() ? 1ull << 20 : 8ull << 20;
    uint64_t pattern_size = SEARCH_PATTERN_SIZE_LIMIT;
    random_state = 77;
    uint8_t *pattern_bytes = arena_allocate(&arena, pattern_size + 1, 1);
    uint8_t *bytes = arena_allocate(&arena, size, 1);
    CHECK(pattern_bytes != nullptr && bytes != nullptr);
    for (uint64_t offset = 0; offset <= pattern_size; offset += 1) pattern_bytes[offset] = (uint8_t)('a' + random_below(26));
    for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = (uint8_t)('a' + random_below(26));
    // Matches at the start, at the end, two that touch, and one that lacks its last byte.
    uint64_t match_offsets[] = {0, size / 4, size / 4 + pattern_size, size / 2, size - pattern_size};
    for (uint64_t offset : match_offsets) memcpy(bytes + offset, pattern_bytes, pattern_size);
    bytes[size / 2 + pattern_size - 1] = '!';
    String text = {bytes, size};
    String pattern = {pattern_bytes, pattern_size};
    Document document;
    CHECK(document_create(&document, text, 0, nullptr));
    SearchOptions options = {true, false};
    FindReplacePlan plan;
    uint64_t start = time_now_nanoseconds();
    CHECK(check_plan(&document, text, pattern, string_literal("short"), options, UINT64_MAX, &plan) ==
          FindReplaceResult::Ok);
    CHECK(plan.match_count == 4 && plan.joined_gap_size == 0);
    CHECK(check_plan(&document, text, pattern, pattern, {false, false}, UINT64_MAX, &plan) == FindReplaceResult::Ok);
    CHECK(plan.match_count == 4 && plan.text_size == 4 * pattern_size);
    CHECK(check_plan(&document, text, pattern, pattern, {false, true}, UINT64_MAX, &plan) == FindReplaceResult::NoMatches);
    document_destroy(&document);
    printf("  a pattern of %llu KB in %llu MB, three plans and their models: %.0f ms\n",
           (unsigned long long)(pattern_size >> 10), (unsigned long long)(size >> 20),
           (double)(time_now_nanoseconds() - start) / 1.0e6);

    // Pattern and text of one repeated byte: a candidate at every offset. The naive model would
    // need the product of the two sizes, so the plan is checked by what it must be.
    memset(pattern_bytes, 'a', pattern_size);
    memset(bytes, 'a', size);
    CHECK(document_create(&document, text, 0, nullptr));
    FindReplaceRequest request = {};
    CHECK(document_snapshot_create(&request.snapshot, &document, &arena));
    request.pattern = pattern;
    request.replacement = string_literal("b");
    request.options = options;
    request.added_room = UINT64_MAX;
    JobControl control = {};
    start = time_now_nanoseconds();
    CHECK(find_replace_plan_create(&plan, &request, &arena, &control) == FindReplaceResult::Ok);
    printf("  the same sizes of one repeated byte: %.0f ms\n", (double)(time_now_nanoseconds() - start) / 1.0e6);
    CHECK(plan.match_count == size / pattern_size && plan.joined_gap_size == 0 && plan.edit_count == size / pattern_size);
    bool is_as_expected = true;
    for (uint32_t index = 0; index < plan.edit_count; index += 1) {
        const DocumentEdit *edit = &plan.edits[index];
        is_as_expected = is_as_expected && edit->offset == index * pattern_size && edit->removed_size == pattern_size &&
                         string_equals(edit->inserted, string_literal("b"));
    }
    CHECK(is_as_expected);
    uint64_t used_size_before_plan = arena.used_size;
    request.options = {true, true};
    CHECK(find_replace_plan_create(&plan, &request, &arena, &control) ==
          (size == pattern_size ? FindReplaceResult::Ok : FindReplaceResult::NoMatches));
    // One byte more than the search takes: nothing matches.
    request.options = options;
    request.pattern = {pattern_bytes, pattern_size + 1};
    pattern_bytes[pattern_size] = 'a';
    CHECK(find_replace_plan_create(&plan, &request, &arena, &control) == FindReplaceResult::NoMatches);
    CHECK(plan.match_count == 0 && plan.edits == nullptr && arena.used_size == used_size_before_plan);
    document_destroy(&document);
    arena_rewind(&arena, used_size);
}

// A document larger than FIND_REPLACE_TEXT_SIZE_LIMIT with its matches spread evenly. Up to
// FIND_REPLACE_EDIT_LIMIT of them are one edit each. More than that are joined, all of them, since
// their gaps are of one size: the text of the edits is then the document between its first and
// its last match, which is more than the limit, and the plan is refused. The snapshot shows one
// megabyte of bytes again and again.
static void test_document_larger_than_text_limit() {
    constexpr uint64_t BLOCK_SIZE = 1ull << 20;
    constexpr uint64_t BLOCK_MATCH_COUNT = 16;
    constexpr uint64_t MATCH_DISTANCE = BLOCK_SIZE / BLOCK_MATCH_COUNT;
    uint64_t used_size = arena.used_size;
    uint8_t *block = arena_allocate(&arena, BLOCK_SIZE, 1);
    CHECK(block != nullptr);
    memset(block, '.', BLOCK_SIZE);
    for (uint64_t index = 0; index < BLOCK_MATCH_COUNT; index += 1) block[index * MATCH_DISTANCE] = 'a';
    uint64_t block_counts[] = {FIND_REPLACE_EDIT_LIMIT / BLOCK_MATCH_COUNT,
                               FIND_REPLACE_TEXT_SIZE_LIMIT / BLOCK_SIZE + FIND_REPLACE_TEXT_SIZE_LIMIT / BLOCK_SIZE / 2};
    for (uint64_t block_count : block_counts) {
        uint64_t used_size_before_snapshot = arena.used_size;
        Piece *pieces = arena_allocate_array<Piece>(&arena, block_count);
        CHECK(pieces != nullptr);
        for (uint64_t index = 0; index < block_count; index += 1) {
            pieces[index] = {};
            pieces[index].size = BLOCK_SIZE;
        }
        FindReplaceRequest request = {};
        request.snapshot.pieces = pieces;
        request.snapshot.piece_count = block_count;
        request.snapshot.original_data = block;
        request.snapshot.size = block_count * BLOCK_SIZE;
        request.snapshot.change_sequence = 1;
        request.snapshot.state_id = 1;
        request.pattern = string_literal("a");
        request.replacement = string_literal("bc");
        request.options = {true, false};
        request.added_room = UINT64_MAX;
        uint64_t match_count = block_count * BLOCK_MATCH_COUNT;
        uint64_t used_size_before_plan = arena.used_size;
        FindReplacePlan plan;
        JobControl control = {};
        uint64_t start = time_now_nanoseconds();
        FindReplaceResult result = find_replace_plan_create(&plan, &request, &arena, &control);
        printf("  %llu matches spread evenly over %llu MB: %s after %.0f ms\n", (unsigned long long)match_count,
               (unsigned long long)(request.snapshot.size >> 20), result == FindReplaceResult::Ok ? "planned" : "refused",
               (double)(time_now_nanoseconds() - start) / 1.0e6);
        CHECK(plan.match_count == match_count);
        if (match_count <= FIND_REPLACE_EDIT_LIMIT) {
            CHECK(result == FindReplaceResult::Ok && plan.joined_gap_size == 0 && plan.text_size == 2 * match_count);
            CHECK(plan.edit_count == match_count);
            bool is_as_expected = plan.edit_count == match_count;
            for (uint64_t index = 0; index < match_count && is_as_expected; index += 1) {
                const DocumentEdit *edit = &plan.edits[index];
                is_as_expected = edit->offset == index * MATCH_DISTANCE && edit->removed_size == 1 &&
                                 string_equals(edit->inserted, string_literal("bc"));
            }
            CHECK(is_as_expected);
        } else {
            CHECK(result == FindReplaceResult::TextTooLarge && plan.joined_gap_size == MATCH_DISTANCE);
            CHECK(plan.text_size == 2 * match_count + (match_count - 1) * (MATCH_DISTANCE - 1));
            CHECK(plan.text_size > FIND_REPLACE_TEXT_SIZE_LIMIT && request.snapshot.size > FIND_REPLACE_TEXT_SIZE_LIMIT);
            CHECK(plan.edits == nullptr && plan.edit_count == 0 && arena.used_size == used_size_before_plan);
        }
        arena_rewind(&arena, used_size_before_snapshot);
    }
    arena_rewind(&arena, used_size);
}

int main() {
    arena = arena_create(1ull << 30);
    test_small();
    test_random();
    test_joined_runs();
    test_longest_pattern();
    test_document_larger_than_text_limit();
    arena_destroy(&arena);
    return test_finish("app_find_replace");
}
