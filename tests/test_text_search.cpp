#include <cstdio>
#include <sys/mman.h>
#include <unistd.h>

#include "base/memory.h"
#include "base/string.h"
#include "test.h"
#include "text/search.h"
#include "text/unicode.h"
#include "text/utf8.h"

#ifdef NDEBUG
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

constexpr uint32_t NO_CODE_POINT = UINT32_MAX - 1;

static uint8_t oracle_fold(uint8_t byte) {
    return byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte - 'A' + 'a') : byte;
}

// A document and, for the oracle, its text as one flat byte array with every decoding step of
// utf8_decode from the start of the text written down.
struct SearchTest {
    Document document;
    String text;
    bool has_steps;
    Array<uint8_t> folded_text;
    Array<uint8_t> is_step_start;          // per offset, including text.size
    Array<uint32_t> code_points_before;    // per step start: the code point of the step that ends there
    Array<uint32_t> code_points_at;        // per step start: the code point of the step that starts there
};

static void search_test_create(SearchTest *test, String text, bool has_steps) {
    *test = {};
    test->text = text;
    test->has_steps = has_steps;
    CHECK(document_create(&test->document, text, 0, nullptr));
    if (!has_steps) return;
    test->folded_text = array_create<uint8_t>(text.size);
    array_append(&test->folded_text, text.size);
    for (uint64_t index = 0; index < text.size; index += 1) test->folded_text.items[index] = oracle_fold(text.data[index]);
    test->is_step_start = array_create<uint8_t>(text.size + 1);
    test->code_points_before = array_create<uint32_t>(text.size + 1);
    test->code_points_at = array_create<uint32_t>(text.size + 1);
    array_append(&test->is_step_start, text.size + 1);
    array_append(&test->code_points_before, text.size + 1);
    array_append(&test->code_points_at, text.size + 1);
    uint32_t code_point_before = NO_CODE_POINT;
    uint64_t offset = 0;
    while (offset < text.size) {
        DecodedCodePoint decoded = utf8_decode(text.data + offset, text.size - offset);
        test->is_step_start.items[offset] = 1;
        test->code_points_before.items[offset] = code_point_before;
        test->code_points_at.items[offset] = decoded.code_point;
        code_point_before = decoded.code_point;
        offset += decoded.size;
    }
    test->is_step_start.items[text.size] = 1;
    test->code_points_before.items[text.size] = code_point_before;
    test->code_points_at.items[text.size] = NO_CODE_POINT;
}

static void search_test_destroy(SearchTest *test) {
    document_destroy(&test->document);
    array_destroy(&test->folded_text);
    array_destroy(&test->is_step_start);
    array_destroy(&test->code_points_before);
    array_destroy(&test->code_points_at);
    *test = {};
}

constexpr uint64_t FRAGMENT_EDIT_LIMIT = 1ull << 16;
static DocumentEdit fragment_edits[FRAGMENT_EDIT_LIMIT];

// Replaces runs of at most `run_size_limit` bytes of [start_offset, end_offset) by themselves,
// `gap_size_limit` or fewer bytes apart, so that the text stays what it is and the range ends up
// in pieces of those sizes.
static void search_test_fragment(SearchTest *test, uint64_t start_offset, uint64_t end_offset, uint64_t run_size_limit,
                                 uint64_t gap_size_limit, uint64_t *random_state) {
    uint64_t offset = start_offset;
    while (offset < end_offset) {
        uint64_t edit_count = 0;
        while (offset < end_offset && edit_count < FRAGMENT_EDIT_LIMIT) {
            uint64_t run_size = minimum(end_offset - offset, 1 + random_next(random_state) % run_size_limit);
            fragment_edits[edit_count] = {offset, run_size, {test->text.data + offset, run_size}};
            edit_count += 1;
            offset += run_size + 1 + random_next(random_state) % gap_size_limit;
        }
        CHECK(document_apply_edits(&test->document, fragment_edits, edit_count, 1));
    }
    CHECK(test->document.size == test->text.size);
}

static uint8_t oracle_folded_pattern_bytes[SEARCH_PATTERN_SIZE_LIMIT];

struct OraclePattern {
    String bytes;   // folded into oracle_folded_pattern_bytes when case is ignored
    SearchOptions options;
    bool is_first_word;
    bool is_last_word;
};

static OraclePattern oracle_pattern_create(String pattern, SearchOptions options) {
    OraclePattern result = {pattern, options, false, false};
    if (!options.is_case_sensitive && pattern.size <= SEARCH_PATTERN_SIZE_LIMIT) {
        for (uint64_t index = 0; index < pattern.size; index += 1) {
            oracle_folded_pattern_bytes[index] = oracle_fold(pattern.data[index]);
        }
        result.bytes.data = oracle_folded_pattern_bytes;
    }
    uint64_t offset = 0;
    while (offset < pattern.size) {
        DecodedCodePoint decoded = utf8_decode(pattern.data + offset, pattern.size - offset);
        bool is_word = code_point_class(decoded.code_point) == CodePointClass::Word;
        if (offset == 0) result.is_first_word = is_word;
        result.is_last_word = is_word;
        offset += decoded.size;
    }
    return result;
}

static bool oracle_is_match(const SearchTest *test, const OraclePattern *pattern, uint64_t offset) {
    String text = test->text;
    uint64_t size = pattern->bytes.size;
    if (size == 0 || size > SEARCH_PATTERN_SIZE_LIMIT || offset > text.size || size > text.size - offset) return false;
    const uint8_t *text_bytes = pattern->options.is_case_sensitive ? text.data : test->folded_text.items;
    if (memcmp(text_bytes + offset, pattern->bytes.data, size) != 0) return false;
    uint64_t end_offset = offset + size;
    if (!test->is_step_start.items[offset] || !test->is_step_start.items[end_offset]) return false;
    if (pattern->options.is_whole_word) {
        uint32_t before = test->code_points_before.items[offset];
        uint32_t after = test->code_points_at.items[end_offset];
        if (pattern->is_first_word && before != NO_CODE_POINT && code_point_class(before) == CodePointClass::Word) {
            return false;
        }
        if (pattern->is_last_word && after != NO_CODE_POINT && code_point_class(after) == CodePointClass::Word) return false;
    }
    return true;
}

static uint64_t oracle_search(const SearchTest *test, String pattern, SearchOptions options, uint64_t start_offset,
                              uint64_t end_offset, bool is_backward) {
    OraclePattern oracle_pattern = oracle_pattern_create(pattern, options);
    uint64_t limited_end_offset = minimum(end_offset, test->text.size + 1);
    if (is_backward) {
        for (uint64_t offset = limited_end_offset; offset > start_offset; offset -= 1) {
            if (oracle_is_match(test, &oracle_pattern, offset - 1)) return offset - 1;
        }
    } else {
        for (uint64_t offset = start_offset; offset < limited_end_offset; offset += 1) {
            if (oracle_is_match(test, &oracle_pattern, offset)) return offset;
        }
    }
    return INVALID_OFFSET;
}

static uint64_t replay_seed;
static uint64_t replay_round;
static uint64_t found_count;
static uint64_t not_found_count;

// Compares one search with the oracle and reports what to replay when they differ.
static void check_search(const SearchTest *test, String pattern, SearchOptions options, uint64_t start_offset,
                         uint64_t end_offset, bool is_backward) {
    uint64_t expected = oracle_search(test, pattern, options, start_offset, end_offset, is_backward);
    uint64_t actual = is_backward ? document_search_backward(&test->document, pattern, options, start_offset, end_offset)
                                  : document_search_forward(&test->document, pattern, options, start_offset, end_offset);
    CHECK(actual == expected);
    if (expected == INVALID_OFFSET) {
        not_found_count += 1;
    } else {
        found_count += 1;
    }
    if (actual != expected) {
        fprintf(stderr,
                "  seed %llu round %llu: %s, case %d, word %d, text size %llu, pieces %llu, pattern size %llu, range [%llu, "
                "%llu): "
                "expected %lld, found %lld\n",
                (unsigned long long)replay_seed, (unsigned long long)replay_round, is_backward ? "backward" : "forward",
                options.is_case_sensitive ? 1 : 0, options.is_whole_word ? 1 : 0, (unsigned long long)test->text.size,
                (unsigned long long)test->document.piece_count, (unsigned long long)pattern.size,
                (unsigned long long)start_offset, (unsigned long long)end_offset, (long long)expected, (long long)actual);
    }
}

static void check_search_all(const SearchTest *test, String pattern, uint64_t start_offset, uint64_t end_offset) {
    for (uint32_t variant = 0; variant < 8; variant += 1) {
        SearchOptions options = {(variant & 1) != 0, (variant & 2) != 0};
        check_search(test, pattern, options, start_offset, end_offset, (variant & 4) != 0);
    }
}

enum struct TextKind : uint8_t {
    TwoLetters,   // matches and near matches everywhere
    Words,        // letters of both cases, '_', digits and separators
    Utf8,         // code points of 1 to 4 bytes of every class, and a few invalid bytes
    Bytes,        // lead and continuation bytes in any order: mostly invalid
    Periodic,     // a short unit repeated, with a few bytes changed
};

// clang-format off
static const char *const UTF8_UNITS[] = {
    "a", "b", "A", "B", " ", "_", "-", "\n",
    "\xC3\xA9", "\xC3\x89", "\xC3\xA9", "\xE2\x82\xAC", "\xE4\xB8\xAD", "\xCC\x81",
    "\xF0\x9F\x98\x80", "\xF0\x90\x90\x80", "\xE2\x80\x8B", "\xC2\xA0",
    // Not valid UTF-8: lone continuation and lead bytes, cut sequences, a surrogate, an overlong form.
    "\x80", "\xFF", "\xC3", "\xE2\x82", "\xF0\x9F", "\xED\xA0\x80", "\xC0\xAF",
};
// clang-format on
constexpr uint64_t UTF8_UNIT_COUNT = sizeof(UTF8_UNITS) / sizeof(UTF8_UNITS[0]);
constexpr uint64_t UTF8_VALID_UNIT_COUNT = 18;

static void fill_text(uint8_t *bytes, uint64_t size, TextKind kind, uint64_t *random_state) {
    static const uint8_t WORD_BYTES[] = "aabbcAB_1 \n.(";
    static const uint8_t LOOSE_BYTES[] = {'a', 'A', 0x80, 0xA9, 0xC3, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, ' '};
    uint64_t offset = 0;
    switch (kind) {
    case TextKind::TwoLetters:
        for (; offset < size; offset += 1) bytes[offset] = random_next(random_state) % 3 == 0 ? 'b' : 'a';
        break;
    case TextKind::Words:
        for (; offset < size; offset += 1) bytes[offset] = WORD_BYTES[random_next(random_state) % (sizeof(WORD_BYTES) - 1)];
        break;
    case TextKind::Utf8:
        while (offset < size) {
            uint64_t unit_count = random_next(random_state) % 16 == 0 ? UTF8_UNIT_COUNT : UTF8_VALID_UNIT_COUNT;
            String unit = string_from_c_string(UTF8_UNITS[random_next(random_state) % unit_count]);
            uint64_t unit_size = minimum(unit.size, size - offset);
            memcpy(bytes + offset, unit.data, unit_size);
            offset += unit_size;
        }
        break;
    case TextKind::Bytes:
        for (; offset < size; offset += 1) bytes[offset] = LOOSE_BYTES[random_next(random_state) % sizeof(LOOSE_BYTES)];
        break;
    case TextKind::Periodic: {
        uint64_t unit_size = 1 + random_next(random_state) % 7;
        for (; offset < size; offset += 1) {
            bytes[offset] = offset < unit_size ? (uint8_t)('a' + random_next(random_state) % 2) : bytes[offset - unit_size];
        }
        uint64_t change_count = random_next(random_state) % (size / 64 + 2);
        for (uint64_t change = 0; change < change_count && size > 0; change += 1) {
            bytes[random_next(random_state) % size] = (uint8_t)("abAB"[random_next(random_state) % 4]);
        }
        break;
    }
    }
}

static uint8_t toggle_ascii_case(uint8_t byte) {
    bool is_letter = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
    return is_letter ? (uint8_t)(byte ^ 0x20) : byte;
}

// A pattern of at most `size_limit` bytes in `bytes`: usually a slice of the text, which may start
// and end inside code points, sometimes with one byte changed or with the case of letters changed.
static String random_pattern(const SearchTest *test, TextKind kind, uint64_t size_limit, uint8_t *bytes,
                             uint64_t *random_state) {
    uint64_t size_class = random_next(random_state) % 10;
    uint64_t class_limit = size_class < 4 ? 6 : (size_class < 7 ? 40 : size_limit);
    uint64_t size = 1 + random_next(random_state) % minimum(class_limit, size_limit);
    if (random_next(random_state) % 8 != 0 && test->text.size > 0) {
        size = minimum(size, test->text.size);
        memcpy(bytes, test->text.data + random_next(random_state) % (test->text.size - size + 1), size);
    } else {
        fill_text(bytes, size, kind, random_state);
    }
    if (random_next(random_state) % 3 == 0) fill_text(bytes + random_next(random_state) % size, 1, kind, random_state);
    if (random_next(random_state) % 4 == 0) {
        for (uint64_t offset = 0; offset < size; offset += 1) {
            if (random_next(random_state) % 2 == 0) bytes[offset] = toggle_ascii_case(bytes[offset]);
        }
    }
    return {bytes, size};
}

static void random_range(uint64_t text_size, uint64_t *random_state, uint64_t *start_offset, uint64_t *end_offset) {
    uint64_t first = random_next(random_state) % (text_size + 3);
    uint64_t second = random_next(random_state) % (text_size + 3);
    switch (random_next(random_state) % 8) {
    case 0:
    case 1:
    case 2:
        *start_offset = 0;
        *end_offset = text_size;
        break;
    case 3:
        *start_offset = minimum(first, second);
        *end_offset = UINT64_MAX;
        break;
    case 4:
        *start_offset = first;
        *end_offset = first;
        break;
    case 5:
        *start_offset = first;
        *end_offset = second;
        break;
    default:
        *start_offset = minimum(first, second);
        *end_offset = maximum(first, second);
        break;
    }
}

enum struct PieceShape : uint8_t {
    One,
    SingleBytes,   // every byte its own piece
    Small,         // pieces of 1 to 4 bytes
    Mixed,         // pieces of 1 to 64 bytes between pieces of up to 300
    Islands,       // one fragmented stretch inside large pieces
    Large,         // pieces of up to 40 KB
};

static void search_test_shape(SearchTest *test, PieceShape shape, uint64_t *random_state) {
    uint64_t size = test->text.size;
    switch (shape) {
    case PieceShape::One: break;
    case PieceShape::SingleBytes: search_test_fragment(test, 0, size, 1, 1, random_state); break;
    case PieceShape::Small: search_test_fragment(test, 0, size, 4, 4, random_state); break;
    case PieceShape::Mixed: search_test_fragment(test, 0, size, 64, 300, random_state); break;
    case PieceShape::Large: search_test_fragment(test, 0, size, 40000, 40000, random_state); break;
    case PieceShape::Islands: {
        uint64_t first = random_next(random_state) % (size + 1);
        uint64_t second = random_next(random_state) % (size + 1);
        search_test_fragment(test, minimum(first, second), maximum(first, second), 8, 8, random_state);
        break;
    }
    }
}

static uint8_t test_text_bytes[SEARCH_PATTERN_SIZE_LIMIT + 16];
static uint8_t test_pattern_bytes[SEARCH_PATTERN_SIZE_LIMIT + 16];

// Memory between two inaccessible pages. `data` touches the page behind it, or the page in front of
// it when is_at_start, so that a read past that end of the bytes faults in every kind of run.
struct FencedBytes {
    uint8_t *data;
    uint8_t *mapping;
    uint64_t mapping_size;
};

static FencedBytes fenced_bytes_create(uint64_t size, bool is_at_start) {
    uint64_t page_size = (uint64_t)getpagesize();
    uint64_t inner_size = memory_round_up_to_page(maximum<uint64_t>(size, 1));
    FencedBytes bytes = {};
    bytes.mapping_size = inner_size + 2 * page_size;
    void *mapping = mmap(nullptr, bytes.mapping_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ASSERT(mapping != MAP_FAILED);
    bytes.mapping = (uint8_t *)mapping;
    ASSERT(mprotect(bytes.mapping, page_size, PROT_NONE) == 0);
    ASSERT(mprotect(bytes.mapping + page_size + inner_size, page_size, PROT_NONE) == 0);
    bytes.data = bytes.mapping + page_size + (is_at_start ? 0 : inner_size - size);
    return bytes;
}

static void fenced_bytes_destroy(FencedBytes *bytes) {
    if (bytes->mapping != nullptr) munmap(bytes->mapping, bytes->mapping_size);
    *bytes = {};
}

// Texts and patterns lie against a fence, alternately with their start and with their end.
static void run_random_test(uint64_t seed, uint64_t text_count, uint64_t search_count, TextKind kind, PieceShape shape,
                            uint64_t text_size_limit, uint64_t pattern_size_limit) {
    uint64_t random_state = seed;
    replay_seed = seed;
    FencedBytes pattern_fence = fenced_bytes_create(pattern_size_limit, true);
    for (uint64_t text_index = 0; text_index < text_count; text_index += 1) {
        uint64_t text_size = random_next(&random_state) % (text_size_limit + 1);
        if (random_next(&random_state) % 4 != 0) text_size = text_size_limit - text_size % (text_size_limit / 8 + 1);
        FencedBytes text = fenced_bytes_create(text_size, text_index % 2 == 0);
        fill_text(text.data, text_size, kind, &random_state);
        SearchTest test;
        search_test_create(&test, {text.data, text_size}, true);
        search_test_shape(&test, shape, &random_state);
        for (uint64_t search = 0; search < search_count; search += 1) {
            replay_round = text_index * search_count + search;
            String pattern = random_pattern(&test, kind, pattern_size_limit, test_pattern_bytes, &random_state);
            uint64_t fence_size = pattern_fence.mapping_size - 2 * (uint64_t)getpagesize();
            uint8_t *fenced_pattern = pattern_fence.data + (search % 2 == 0 ? 0 : fence_size - pattern.size);
            memcpy(fenced_pattern, pattern.data, pattern.size);
            uint64_t start_offset;
            uint64_t end_offset;
            random_range(text_size, &random_state, &start_offset, &end_offset);
            check_search_all(&test, {fenced_pattern, pattern.size}, start_offset, end_offset);
        }
        search_test_destroy(&test);
        fenced_bytes_destroy(&text);
    }
    fenced_bytes_destroy(&pattern_fence);
}

// Round counts for the optimized build; the other builds are several times slower per round.
static uint64_t scaled(uint64_t count) {
    if (memory_is_guarded()) return maximum<uint64_t>(count / 20, 1);
    return IS_OPTIMIZED_BUILD ? count : maximum<uint64_t>(count / 4, 1);
}

constexpr PieceShape FRAGMENTED_SHAPES[] = {PieceShape::SingleBytes, PieceShape::Small, PieceShape::Mixed,
                                            PieceShape::Islands};
constexpr PieceShape LARGE_TEXT_SHAPES[] = {PieceShape::One, PieceShape::SingleBytes, PieceShape::Mixed, PieceShape::Islands,
                                            PieceShape::Large};
constexpr TextKind TEXT_KINDS[] = {TextKind::TwoLetters, TextKind::Words, TextKind::Utf8, TextKind::Bytes,
                                   TextKind::Periodic};

static void test_random_one_piece() {
    uint64_t seed = 1000;
    for (TextKind kind : TEXT_KINDS) {
        run_random_test(seed++, scaled(400), 40, kind, PieceShape::One, 40, 40);
        run_random_test(seed++, scaled(100), 40, kind, PieceShape::One, 600, 600);
    }
}

static void test_random_many_pieces() {
    uint64_t seed = 2000;
    for (TextKind kind : TEXT_KINDS) {
        for (PieceShape shape : FRAGMENTED_SHAPES) {
            run_random_test(seed++, scaled(100), 40, kind, shape, 40, 40);
            run_random_test(seed++, scaled(40), 40, kind, shape, 2000, 600);
        }
    }
}

// Texts that take several fills of the buffer, and patterns up to the limit.
static void test_random_large() {
    uint64_t seed = 3000;
    for (TextKind kind : TEXT_KINDS) {
        for (PieceShape shape : LARGE_TEXT_SHAPES) {
            run_random_test(seed++, scaled(3), IS_OPTIMIZED_BUILD ? 12 : 5, kind, shape, 300000, SEARCH_PATTERN_SIZE_LIMIT);
        }
    }
}

constexpr PieceShape SMALL_TEXT_SHAPES[] = {PieceShape::One, PieceShape::SingleBytes, PieceShape::Small};
constexpr SearchOptions EXACT = {true, false};
constexpr SearchOptions IGNORING_CASE = {false, false};
constexpr SearchOptions EXACT_WORD = {true, true};
constexpr SearchOptions IGNORING_CASE_WORD = {false, true};

// Both return what the search found, after comparing it with the oracle, so that expectations written
// by hand hold the oracle to account as well.
static uint64_t search_forward(const SearchTest *test, const char *pattern, SearchOptions options) {
    check_search(test, string_from_c_string(pattern), options, 0, UINT64_MAX, false);
    return document_search_forward(&test->document, string_from_c_string(pattern), options, 0, UINT64_MAX);
}

static uint64_t search_backward(const SearchTest *test, const char *pattern, SearchOptions options) {
    check_search(test, string_from_c_string(pattern), options, 0, UINT64_MAX, true);
    return document_search_backward(&test->document, string_from_c_string(pattern), options, 0, UINT64_MAX);
}

// Every range of a small text, in every piece shape, against the oracle.
static void check_every_range(const char *text, const char *pattern) {
    uint64_t random_state = 7;
    String text_string = string_from_c_string(text);
    for (PieceShape shape : SMALL_TEXT_SHAPES) {
        SearchTest test;
        search_test_create(&test, text_string, true);
        search_test_shape(&test, shape, &random_state);
        for (uint64_t start_offset = 0; start_offset <= text_string.size + 1; start_offset += 1) {
            for (uint64_t end_offset = 0; end_offset <= text_string.size + 1; end_offset += 1) {
                check_search_all(&test, string_from_c_string(pattern), start_offset, end_offset);
            }
        }
        search_test_destroy(&test);
    }
}

static void test_empty_and_refused_input() {
    replay_seed = 0;
    replay_round = 0;
    Document zero_document = {};
    CHECK(document_search_forward(&zero_document, string_literal("a"), EXACT, 0, UINT64_MAX) == INVALID_OFFSET);
    CHECK(document_search_backward(&zero_document, string_literal("a"), EXACT, 0, UINT64_MAX) == INVALID_OFFSET);

    SearchTest empty;
    search_test_create(&empty, {}, true);
    check_search_all(&empty, string_literal("a"), 0, 0);
    check_search_all(&empty, string_literal("a"), 0, UINT64_MAX);
    CHECK(search_forward(&empty, "a", EXACT) == INVALID_OFFSET);
    CHECK(search_backward(&empty, "a", IGNORING_CASE_WORD) == INVALID_OFFSET);
    search_test_destroy(&empty);

    SearchTest test;
    search_test_create(&test, string_literal("abcabc"), true);
    CHECK(document_search_forward(&test.document, {}, EXACT, 0, 6) == INVALID_OFFSET);
    CHECK(document_search_backward(&test.document, {}, EXACT, 0, 6) == INVALID_OFFSET);
    CHECK(document_search_forward(&test.document, {test.text.data, 0}, IGNORING_CASE, 0, 6) == INVALID_OFFSET);
    CHECK(search_forward(&test, "abcabca", EXACT) == INVALID_OFFSET);
    CHECK(search_backward(&test, "abcabca", EXACT) == INVALID_OFFSET);
    CHECK(search_forward(&test, "abcabc", EXACT) == 0);
    CHECK(search_backward(&test, "abcabc", EXACT) == 0);
    search_test_destroy(&test);

    // One byte above the limit matches nowhere, although the text holds it; at the limit it matches.
    uint64_t text_size = SEARCH_PATTERN_SIZE_LIMIT + 9;
    memset(test_text_bytes, 'a', text_size);
    search_test_create(&test, {test_text_bytes, text_size}, true);
    memset(test_pattern_bytes, 'a', SEARCH_PATTERN_SIZE_LIMIT + 1);
    String long_pattern = {test_pattern_bytes, SEARCH_PATTERN_SIZE_LIMIT + 1};
    String limit_pattern = {test_pattern_bytes, SEARCH_PATTERN_SIZE_LIMIT};
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        CHECK(document_search_forward(&test.document, long_pattern, EXACT, 0, UINT64_MAX) == INVALID_OFFSET);
        CHECK(document_search_backward(&test.document, long_pattern, IGNORING_CASE, 0, UINT64_MAX) == INVALID_OFFSET);
        CHECK(document_search_forward(&test.document, limit_pattern, EXACT, 0, UINT64_MAX) == 0);
        CHECK(document_search_forward(&test.document, limit_pattern, IGNORING_CASE, 3, UINT64_MAX) == 3);
        CHECK(document_search_backward(&test.document, limit_pattern, EXACT, 0, UINT64_MAX) == 9);
        CHECK(document_search_backward(&test.document, limit_pattern, IGNORING_CASE, 0, 9) == 8);
        CHECK(document_search_forward(&test.document, limit_pattern, EXACT_WORD, 0, UINT64_MAX) == INVALID_OFFSET);
        CHECK(document_search_backward(&test.document, limit_pattern, IGNORING_CASE_WORD, 0, UINT64_MAX) == INVALID_OFFSET);
        uint64_t random_state = 11;
        search_test_fragment(&test, 0, text_size, 3, 3, &random_state);
    }
    search_test_destroy(&test);
}

static void test_ranges() {
    replay_seed = 0;
    replay_round = 0;
    // The pattern is longer than the range: a match only has to start inside it.
    check_every_range("xxabcabcabxabcabcabcxx", "abcabcabc");
    check_every_range("aaaaaaaa", "aaa");
    check_every_range("abababababab", "abab");
    check_every_range("a", "a");
    check_every_range("ab", "ba");
    // Ranges that start and end inside code points, patterns that are whole code points and parts of them.
    const char *text = "\xE2\x82\xAC\xC3\xA9\xF0\x9F\x98\x80\xE2\x82\xAC\xC3\xA9\x82\xAC\xF0\x9F\x98\x80\xC3";
    check_every_range(text, "\xE2\x82\xAC");
    check_every_range(text, "\x82\xAC");
    check_every_range(text, "\xAC");
    check_every_range(text, "\xE2\x82");
    check_every_range(text, "\xAC\xC3\xA9");
    check_every_range(text, "\xC3\xA9\xF0\x9F\x98\x80");
    check_every_range(text, "\xF0\x9F\x98");
    check_every_range(text, "\x9F\x98\x80");
    check_every_range(text, "\xC3");
    check_every_range(text, "\x80");
}

static void test_match_conditions() {
    replay_seed = 0;
    replay_round = 0;
    SearchTest test;

    // U+00E9 is C3 A9. Neither of its bytes matches alone, but each does where it is an invalid byte.
    search_test_create(&test, string_literal("\xC3\xA9 \xA9 \xC3 \xC3"), true);
    CHECK(search_forward(&test, "\xA9", EXACT) == 3);
    CHECK(search_backward(&test, "\xA9", EXACT) == 3);
    CHECK(search_forward(&test, "\xC3", EXACT) == 5);
    CHECK(search_backward(&test, "\xC3", EXACT) == 7);
    CHECK(search_forward(&test, "\xC3\xA9", EXACT) == 0);
    CHECK(search_forward(&test, "\xA9 ", EXACT) == 3);
    CHECK(search_forward(&test, " \xC3", EXACT) == 4);
    CHECK(search_backward(&test, " \xC3", EXACT) == 6);
    search_test_destroy(&test);

    // Case: only ASCII letters fold. '@' and '`', '[' and '{' differ by the case bit and are not letters;
    // U+00C9 (C3 89) is not U+00E9 (C3 A9).
    search_test_create(&test, string_literal("@[ `{ Az aZ \xC3\x89 \xC3\xA9 az"), true);
    CHECK(search_forward(&test, "`{", IGNORING_CASE) == 3);
    CHECK(search_forward(&test, "@[", IGNORING_CASE) == 0);
    CHECK(search_backward(&test, "@[", IGNORING_CASE) == 0);
    CHECK(search_forward(&test, "`", IGNORING_CASE) == 3);
    CHECK(search_backward(&test, "@", IGNORING_CASE) == 0);
    CHECK(search_forward(&test, "{", IGNORING_CASE) == 4);
    CHECK(search_backward(&test, "[", IGNORING_CASE) == 1);
    CHECK(search_forward(&test, "az", EXACT) == 18);
    CHECK(search_forward(&test, "az", IGNORING_CASE) == 6);
    CHECK(search_forward(&test, "AZ", IGNORING_CASE) == 6);
    CHECK(search_backward(&test, "AZ", IGNORING_CASE) == 18);
    CHECK(search_backward(&test, "Az", EXACT) == 6);
    CHECK(search_forward(&test, "\xC3\xA9", IGNORING_CASE) == 15);
    CHECK(search_forward(&test, "\xC3\x89", IGNORING_CASE) == 12);
    CHECK(search_backward(&test, "\xC3\x89", IGNORING_CASE) == 12);
    search_test_destroy(&test);

    //                                            0   4      11   16   21  25
    search_test_create(&test, string_literal("foo foobar _foo foo_ Foo foo"), true);
    CHECK(search_forward(&test, "foo", EXACT_WORD) == 0);
    CHECK(search_backward(&test, "foo", EXACT_WORD) == 25);
    CHECK(document_search_forward(&test.document, string_literal("foo"), EXACT_WORD, 1, UINT64_MAX) == 25);
    CHECK(document_search_forward(&test.document, string_literal("foo"), IGNORING_CASE_WORD, 1, UINT64_MAX) == 21);
    CHECK(document_search_backward(&test.document, string_literal("foo"), EXACT_WORD, 0, 25) == 0);
    CHECK(document_search_backward(&test.document, string_literal("FOO"), IGNORING_CASE_WORD, 0, 25) == 21);
    CHECK(search_forward(&test, "foobar", EXACT_WORD) == 4);
    CHECK(search_forward(&test, "bar", EXACT_WORD) == INVALID_OFFSET);
    CHECK(search_forward(&test, "bar", EXACT) == 7);
    // Only the ends of the pattern that are of class Word are held to the rule.
    CHECK(search_forward(&test, " foo", EXACT_WORD) == 20 + 4);
    CHECK(search_forward(&test, "foo ", EXACT_WORD) == 0);
    CHECK(search_forward(&test, "o f", EXACT_WORD) == INVALID_OFFSET);
    CHECK(search_forward(&test, "o f", EXACT) == 2);
    CHECK(search_forward(&test, "_", EXACT_WORD) == INVALID_OFFSET);
    CHECK(search_forward(&test, " ", EXACT_WORD) == 3);
    search_test_destroy(&test);

    // Code points of class Word outside ASCII: U+00E9, U+4E2D, and the combining mark U+0301.
    // U+20AC and an invalid byte are not.
    search_test_create(&test,
                       string_literal("\xC3\xA9"
                                      "a a\xC3\xA9 a\xCC\x81 \xE4\xB8\xAD"
                                      "a \xE2\x82\xAC"
                                      "a\xE2\x82\xAC \xFF"
                                      "a\xFF"),
                       true);
    CHECK(search_forward(&test, "a", EXACT_WORD) == 20);
    CHECK(search_backward(&test, "a", EXACT_WORD) == 26);
    CHECK(search_forward(&test, "a", EXACT) == 2);
    CHECK(search_forward(&test, "\xC3\xA9", EXACT_WORD) == INVALID_OFFSET);
    CHECK(search_forward(&test, "a\xC3\xA9", EXACT_WORD) == 4);
    CHECK(search_forward(&test, "\xE2\x82\xAC", EXACT_WORD) == 17);
    CHECK(search_forward(&test, "\xFF", EXACT_WORD) == 25);
    search_test_destroy(&test);
}

// A match that ends 0 to 4 bytes in front of the end of the document, with every kind of code point
// and of cut or loose sequence in those bytes: what follows a match is decoded from the bytes that
// the document has left, and nothing follows a match that ends the document.
static void test_match_end_near_document_end() {
    replay_seed = 0;
    replay_round = 0;
    // clang-format off
    static const char *const TAILS[] = {
        "", "a", "_", "-", " ", "\n", "a-", "-a",
        "\xC3\xA9", "\xC3", "\xA9", "\xC3\xA9-", "\xC3-", "\xC2\xA0", "\xCC\x81",
        "\xE4\xB8\xAD", "\xE4\xB8", "\xE4", "\xB8\xAD", "\xAD", "\xE4\xB8\xAD-", "\xE4\xB8-", "\xE2\x80\x8B",
        "\xF0\x90\x90\x80", "\xF0\x90\x90", "\xF0\x90", "\xF0", "\x90\x90\x80", "\xF0\x9F\x98\x80", "\xF0\x9F\x98",
        "\xFF", "\xED\xA0\x80", "\xC0\xAF",
    };
    static const char *const HEADS[] = {"ab", "- ab", "\xC3\xA9", "a\xE4\xB8\xAD", "\xA9", "b\xF0\x90\x90"};
    static const char *const PATTERNS[] = {"ab", "b", "\xC3\xA9", "\xE4\xB8\xAD", "\xA9", "\xB8\xAD", "\xF0\x90\x90", "\x90"};
    // clang-format on
    for (const char *head : HEADS) {
        for (const char *tail : TAILS) {
            char text[16];
            snprintf(text, sizeof(text), "%s%s", head, tail);
            for (const char *pattern : PATTERNS) check_every_range(text, pattern);
        }
    }

    SearchTest test;
    search_test_create(&test, string_literal("ab\xC3\xA9"), true);
    CHECK(search_forward(&test, "ab", EXACT) == 0);
    CHECK(search_forward(&test, "ab", EXACT_WORD) == INVALID_OFFSET);
    CHECK(search_backward(&test, "ab", IGNORING_CASE_WORD) == INVALID_OFFSET);
    search_test_destroy(&test);
    // Cut off by the end of the document, a sequence is invalid bytes, which are not of class Word.
    search_test_create(&test, string_literal("ab\xC3"), true);
    CHECK(search_forward(&test, "ab", EXACT_WORD) == 0);
    CHECK(search_backward(&test, "AB", IGNORING_CASE_WORD) == 0);
    search_test_destroy(&test);
    search_test_create(&test, string_literal("ab\xF0\x90\x90\x80"), true);
    CHECK(search_forward(&test, "ab", EXACT_WORD) == INVALID_OFFSET);
    CHECK(search_forward(&test, "ab\xF0\x90\x90\x80", EXACT_WORD) == 0);
    CHECK(search_backward(&test, "ab\xF0\x90\x90\x80", EXACT_WORD) == 0);
    search_test_destroy(&test);
    search_test_create(&test, string_literal("ab\xF0\x90\x90"), true);
    CHECK(search_forward(&test, "ab", EXACT_WORD) == 0);
    CHECK(search_backward(&test, "ab", EXACT_WORD) == 0);
    CHECK(search_forward(&test, "ab\xF0\x90", EXACT) == 0);
    CHECK(search_forward(&test, "ab\xF0\x90\x90", EXACT_WORD) == 0);
    search_test_destroy(&test);
    search_test_create(&test, string_literal("\xE4\xB8\xAD\xE4\xB8\xAD"), true);
    CHECK(search_forward(&test, "\xE4\xB8\xAD", EXACT) == 0);
    CHECK(search_forward(&test, "\xE4\xB8\xAD", EXACT_WORD) == INVALID_OFFSET);
    CHECK(search_forward(&test, "\xE4\xB8\xAD\xE4\xB8\xAD", EXACT_WORD) == 0);
    search_test_destroy(&test);
}

// The size of the texts whose searches are timed: large enough to time in the optimized build, small
// enough elsewhere to keep the run short.
static uint64_t timed_text_size(uint64_t optimized_size) {
    if (memory_is_guarded()) return optimized_size / 64;
    return IS_OPTIMIZED_BUILD ? optimized_size : optimized_size / 32;
}

constexpr uint64_t TIMED_TEXT_SIZE_LIMIT = 64ull << 20;
constexpr uint64_t TIMED_PASSED_SIZE_MINIMUM = 100000;
// In megabytes per second, for the optimized build: a fiftieth of the slowest case measured, which
// runs at 100 to 150. Only a search whose cost grows with range size times pattern size is slower.
constexpr double TIMED_SPEED_MINIMUM = 2.0;
static Array<uint8_t> timed_text;
static double slowest_megabytes_per_second = 1e30;
static char slowest_label[160];

static void timed_test_create(SearchTest *test, uint64_t size) {
    search_test_create(test, {timed_text.items, size}, false);
}

// Cuts the document into `piece_count` pieces of equal size, alternating between the two stores.
static void search_test_cut_evenly(SearchTest *test, uint64_t piece_count) {
    uint64_t piece_size = test->text.size / piece_count;
    uint64_t edit_count = 0;
    for (uint64_t piece = 0; piece + 1 < piece_count; piece += 2) {
        uint64_t offset = piece * piece_size;
        fragment_edits[edit_count] = {offset, piece_size, {test->text.data + offset, piece_size}};
        edit_count += 1;
    }
    CHECK(document_apply_edits(&test->document, fragment_edits, edit_count, 1));
    CHECK(test->document.piece_count == piece_count || test->document.piece_count == piece_count + 1);
}

// One search over the whole document. Returns megabytes per second over the bytes the search had to
// pass, or 0 when those are too few to time; otherwise the search takes part in the slowest case.
static double timed_search(const SearchTest *test, const char *label, String pattern, SearchOptions options,
                           bool is_backward, uint64_t expected) {
    uint64_t passed_size = test->text.size;
    if (expected != INVALID_OFFSET) passed_size = is_backward ? test->text.size - expected : expected + pattern.size;
    uint64_t actual = INVALID_OFFSET;
    double megabytes_per_second = 0;
    // The speed that is checked is the one by the processor time of this thread; the one by the
    // clock is for the report. Where the speed is checked, a search that looks far too slow is repeated.
    double thread_megabytes_per_second = 0;
    bool is_speed_checked = IS_OPTIMIZED_BUILD && !memory_is_guarded();
    uint32_t attempt_limit = is_speed_checked ? 3 : 1;
    for (uint32_t attempt = 0; attempt < attempt_limit && thread_megabytes_per_second < 10 * TIMED_SPEED_MINIMUM;
         attempt += 1) {
        TestTimes start_times = test_times_now();
        actual = is_backward ? document_search_backward(&test->document, pattern, options, 0, UINT64_MAX)
                             : document_search_forward(&test->document, pattern, options, 0, UINT64_MAX);
        TestTimes times = test_times_since(start_times);
        uint64_t elapsed = maximum<uint64_t>(times.clock_nanoseconds, 1);
        uint64_t thread_elapsed = maximum<uint64_t>(times.thread_nanoseconds, 1);
        megabytes_per_second = maximum(megabytes_per_second, (double)passed_size / 1048576.0 / ((double)elapsed / 1e9));
        thread_megabytes_per_second =
            maximum(thread_megabytes_per_second, (double)passed_size / 1048576.0 / ((double)thread_elapsed / 1e9));
    }
    CHECK(actual == expected);
    if (actual != expected) {
        fprintf(stderr, "  %s: pattern size %llu, case %d, word %d, %s: expected %lld, found %lld\n", label,
                (unsigned long long)pattern.size, options.is_case_sensitive ? 1 : 0, options.is_whole_word ? 1 : 0,
                is_backward ? "backward" : "forward", (long long)expected, (long long)actual);
    }
    if (passed_size < TIMED_PASSED_SIZE_MINIMUM) return 0;
    if (megabytes_per_second < slowest_megabytes_per_second) {
        slowest_megabytes_per_second = megabytes_per_second;
        snprintf(slowest_label, sizeof(slowest_label), "%s, pattern size %llu, %s, %s%s", label,
                 (unsigned long long)pattern.size, is_backward ? "backward" : "forward",
                 options.is_case_sensitive ? "case-sensitive" : "ignoring case",
                 options.is_whole_word ? ", whole word" : "");
    }
    if (is_speed_checked) CHECK(thread_megabytes_per_second > TIMED_SPEED_MINIMUM);
    return megabytes_per_second;
}

// The slowest and the fastest search over ordinary text, in megabytes per second, for each of:
// forward, forward ignoring case, backward, backward ignoring case.
struct SpeedRange {
    double slowest;
    double fastest;
};
static SpeedRange ordinary_text_speeds[4];
static bool is_text_ordinary;

// The four searches of one pattern, forward and backward, case-sensitive and not.
static void timed_searches(const SearchTest *test, const char *label, String pattern, bool is_whole_word,
                           uint64_t expected_forward, uint64_t expected_backward) {
    double speeds[4];
    speeds[0] = timed_search(test, label, pattern, {true, is_whole_word}, false, expected_forward);
    speeds[1] = timed_search(test, label, pattern, {false, is_whole_word}, false, expected_forward);
    speeds[2] = timed_search(test, label, pattern, {true, is_whole_word}, true, expected_backward);
    speeds[3] = timed_search(test, label, pattern, {false, is_whole_word}, true, expected_backward);
    for (uint32_t variant = 0; variant < 4 && is_text_ordinary; variant += 1) {
        SpeedRange *range = &ordinary_text_speeds[variant];
        if (speeds[variant] == 0) continue;
        if (range->slowest == 0 || speeds[variant] < range->slowest) range->slowest = speeds[variant];
        range->fastest = maximum(range->fastest, speeds[variant]);
    }
}

constexpr uint64_t PERIODIC_PATTERN_SIZES[] = {8, 64, 1024, SEARCH_PATTERN_SIZE_LIMIT};
constexpr uint64_t PATHOLOGICAL_PATTERN_SIZES[] = {2, 3, 16, 255, 4096, SEARCH_PATTERN_SIZE_LIMIT};

// "aaaa...a" searched for "aaa...ab" and "baaa...a": the classic inputs that make a naive search
// compare the whole pattern at every offset.
static void test_repeated_byte() {
    uint64_t size = timed_text_size(16ull << 20);
    memset(timed_text.items, 'a', size);
    uint8_t *pattern_bytes = test_pattern_bytes;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        SearchTest test;
        timed_test_create(&test, size);
        uint64_t random_state = 21;
        if (pass == 1) search_test_fragment(&test, 0, size, 64, 300, &random_state);
        for (uint64_t pattern_size : PATHOLOGICAL_PATTERN_SIZES) {
            String pattern = {pattern_bytes, pattern_size};
            memset(pattern_bytes, 'a', pattern_size);
            pattern_bytes[pattern_size - 1] = 'b';
            timed_searches(&test, "aaa...a for aa...ab", pattern, false, INVALID_OFFSET, INVALID_OFFSET);
            pattern_bytes[pattern_size - 1] = 'a';
            pattern_bytes[0] = 'B';
            timed_searches(&test, "aaa...a for Baa...a", pattern, false, INVALID_OFFSET, INVALID_OFFSET);
            pattern_bytes[0] = 'a';
            pattern_bytes[pattern_size / 2] = 'b';
            timed_searches(&test, "aaa...a for a..aba..a", pattern, false, INVALID_OFFSET, INVALID_OFFSET);
            pattern_bytes[pattern_size / 2] = 'a';
            timed_searches(&test, "aaa...a for aa...a", pattern, false, 0, size - pattern_size);
        }
        search_test_destroy(&test);
    }
}

// A candidate at every offset, each refused by a match condition.
static void test_candidates_everywhere() {
    uint64_t size = timed_text_size(8ull << 20);
    uint8_t *pattern_bytes = test_pattern_bytes;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        uint64_t random_state = 22;
        SearchTest test;
        memset(timed_text.items, 'a', size);
        timed_test_create(&test, size);
        if (pass == 1) search_test_fragment(&test, 0, size, 64, 300, &random_state);
        for (uint64_t pattern_size : PATHOLOGICAL_PATTERN_SIZES) {
            memset(pattern_bytes, 'a', pattern_size);
            timed_searches(&test, "aaa...a for the word aa...a", {pattern_bytes, pattern_size}, true, INVALID_OFFSET,
                           INVALID_OFFSET);
        }
        timed_searches(&test, "aaa...a for the word a", string_literal("a"), true, INVALID_OFFSET, INVALID_OFFSET);
        search_test_destroy(&test);

        // U+00E9 repeated: every other offset is inside a code point.
        for (uint64_t offset = 0; offset < size; offset += 1) timed_text.items[offset] = offset % 2 == 0 ? 0xC3 : 0xA9;
        timed_test_create(&test, size);
        if (pass == 1) search_test_fragment(&test, 0, size, 64, 300, &random_state);
        timed_searches(&test, "U+00E9 repeated for its second byte", string_literal("\xA9"), false, INVALID_OFFSET,
                       INVALID_OFFSET);
        timed_searches(&test, "U+00E9 repeated for its first byte", string_literal("\xC3"), false, INVALID_OFFSET,
                       INVALID_OFFSET);
        timed_searches(&test, "U+00E9 repeated for A9 C3", string_literal("\xA9\xC3"), false, INVALID_OFFSET,
                       INVALID_OFFSET);
        timed_searches(&test, "U+00E9 repeated for A9 C3 A9", string_literal("\xA9\xC3\xA9"), false, INVALID_OFFSET,
                       INVALID_OFFSET);
        timed_searches(&test, "U+00E9 repeated for the word U+00E9", string_literal("\xC3\xA9"), true, INVALID_OFFSET,
                       INVALID_OFFSET);
        timed_searches(&test, "U+00E9 repeated for U+00E9 U+00E9", string_literal("\xC3\xA9\xC3\xA9"), false, 0, size - 4);
        search_test_destroy(&test);

        // U+1F600 repeated: three of four offsets are inside a code point, and it is not of class Word.
        for (uint64_t offset = 0; offset < size; offset += 1) {
            timed_text.items[offset] = (uint8_t)("\xF0\x9F\x98\x80"[offset % 4]);
        }
        timed_test_create(&test, size);
        if (pass == 1) search_test_fragment(&test, 0, size, 64, 300, &random_state);
        timed_searches(&test, "U+1F600 repeated for 9F 98", string_literal("\x9F\x98"), true, INVALID_OFFSET,
                       INVALID_OFFSET);
        timed_searches(&test, "U+1F600 repeated for 80 F0", string_literal("\x80\xF0"), false, INVALID_OFFSET,
                       INVALID_OFFSET);
        timed_searches(&test, "U+1F600 repeated for the word U+1F600", string_literal("\xF0\x9F\x98\x80"), true, 0,
                       size - 4);
        search_test_destroy(&test);
    }
}

static void fill_repeated(uint8_t *bytes, uint64_t size, String unit) {
    for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = unit.data[offset % unit.size];
}

static uint8_t other_letter(uint8_t byte) {
    return byte == 'a' ? 'b' : 'a';
}

// Periodic patterns with one mismatch at every offset, in periodic text without and with a copy
// of the pattern, and in periodic text that is broken once per pattern size; every range
// end near the interesting places, against the oracle.
static void test_periodic_against_oracle() {
    constexpr uint64_t TEXT_SIZE = 160;
    static const char *const UNITS[] = {"ab", "aab", "abaab", "aaab", "abb", "a"};
    static const uint64_t PATTERN_SIZES[] = {1, 2, 3, 4, 5, 7, 8, 12, 13, 24};
    uint64_t random_state = 41;
    replay_seed = 41;
    replay_round = 0;
    uint8_t *text = test_text_bytes;
    uint8_t *pattern_bytes = test_pattern_bytes;
    for (const char *unit_text : UNITS) {
        String unit = string_from_c_string(unit_text);
        for (uint64_t pattern_size : PATTERN_SIZES) {
            if (memory_is_guarded() && pattern_size % 4 == 1) continue;
            for (uint64_t mismatch = 0; mismatch <= pattern_size; mismatch += 1) {
                replay_round += 1;
                uint64_t phase = random_next(&random_state) % unit.size;
                for (uint64_t index = 0; index < pattern_size; index += 1) {
                    pattern_bytes[index] = unit.data[(phase + index) % unit.size];
                }
                // At mismatch == pattern_size the pattern is left periodic.
                if (mismatch < pattern_size) pattern_bytes[mismatch] = other_letter(pattern_bytes[mismatch]);
                String pattern = {pattern_bytes, pattern_size};
                for (uint32_t text_variant = 0; text_variant < 3; text_variant += 1) {
                    fill_repeated(text, TEXT_SIZE, unit);
                    uint64_t planted_offset = 40 + random_next(&random_state) % 60;
                    if (text_variant == 1) memcpy(text + planted_offset, pattern_bytes, pattern_size);
                    if (text_variant == 2) {
                        for (uint64_t offset = random_next(&random_state) % (pattern_size + 1); offset < TEXT_SIZE;
                             offset += pattern_size + random_next(&random_state) % 3) {
                            text[offset] = other_letter(text[offset]);
                        }
                    }
                    SearchTest test;
                    search_test_create(&test, {text, TEXT_SIZE}, true);
                    if (random_next(&random_state) % 2 == 0) search_test_fragment(&test, 0, TEXT_SIZE, 3, 3, &random_state);
                    check_search_all(&test, pattern, 0, UINT64_MAX);
                    check_search_all(&test, pattern, planted_offset, planted_offset + 1);
                    check_search_all(&test, pattern, planted_offset + 1, UINT64_MAX);
                    check_search_all(&test, pattern, 0, planted_offset);
                    check_search_all(&test, pattern, random_next(&random_state) % TEXT_SIZE,
                                     random_next(&random_state) % TEXT_SIZE);
                    search_test_destroy(&test);
                }
            }
        }
    }
}

// "abab...ab" searched for periodic patterns with one mismatch at every kind of offset: no match
// anywhere, and one match in the middle of the text.
static void test_periodic_mismatch() {
    uint64_t size = timed_text_size(8ull << 20);
    uint8_t *pattern_bytes = test_pattern_bytes;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        for (uint64_t pattern_size : PERIODIC_PATTERN_SIZES) {
            uint64_t mismatches[] = {0, 1, pattern_size / 2 - 1, pattern_size / 2, pattern_size - 2, pattern_size - 1};
            SearchTest test;
            uint64_t random_state = 42;
            fill_repeated(timed_text.items, size, string_literal("ab"));
            timed_test_create(&test, size);
            if (pass == 1) search_test_fragment(&test, 0, size, 64, 300, &random_state);
            for (uint64_t mismatch : mismatches) {
                fill_repeated(pattern_bytes, pattern_size, string_literal("ab"));
                pattern_bytes[mismatch] = other_letter(pattern_bytes[mismatch]);
                char label[64];
                snprintf(label, sizeof(label), "abab...ab, mismatch at %llu", (unsigned long long)mismatch);
                timed_searches(&test, label, {pattern_bytes, pattern_size}, false, INVALID_OFFSET, INVALID_OFFSET);
            }
            search_test_destroy(&test);

            // The same patterns where each matches once: the text is "abab...ab" around one copy.
            for (uint64_t mismatch : mismatches) {
                if (mismatch != 0 && mismatch != pattern_size / 2 && mismatch != pattern_size - 1) continue;
                fill_repeated(pattern_bytes, pattern_size, string_literal("ab"));
                pattern_bytes[mismatch] = other_letter(pattern_bytes[mismatch]);
                uint64_t planted_offset = size / 2;
                fill_repeated(timed_text.items, size, string_literal("ab"));
                memcpy(timed_text.items + planted_offset, pattern_bytes, pattern_size);
                timed_test_create(&test, size);
                if (pass == 1) search_test_fragment(&test, 0, size, 64, 300, &random_state);
                char label[64];
                snprintf(label, sizeof(label), "abab...ab with one match, mismatch at %llu", (unsigned long long)mismatch);
                timed_searches(&test, label, {pattern_bytes, pattern_size}, false, planted_offset, planted_offset);
                search_test_destroy(&test);
            }
        }
    }
}

// A pattern at the size limit in a 64 MB document of a thousand pieces, each a little longer than
// the pattern, so that wherever the pattern is compared it reaches into the next piece.
static void test_large_pattern_in_many_pieces() {
    uint64_t size = timed_text_size(64ull << 20);
    uint64_t pattern_size = SEARCH_PATTERN_SIZE_LIMIT;
    uint64_t planted_offset = size / 2 + 12345;
    uint8_t *pattern_bytes = test_pattern_bytes;
    for (uint32_t text_variant = 0; text_variant < 3; text_variant += 1) {
        const char *found_label = "";
        const char *absent_label = "";
        uint64_t random_state = 51;
        if (text_variant == 0) {
            fill_text(timed_text.items, size, TextKind::Words, &random_state);
            memcpy(pattern_bytes, timed_text.items + planted_offset, pattern_size);
            found_label = "random text for a slice of it";
            absent_label = "random text for a slice with one # in it";
        } else if (text_variant == 1) {
            fill_repeated(timed_text.items, size, string_literal("ab"));
            fill_repeated(pattern_bytes, pattern_size, string_literal("ab"));
            pattern_bytes[pattern_size / 2] = 'b';
            memcpy(timed_text.items + planted_offset, pattern_bytes, pattern_size);
            found_label = "abab...ab for abab...abbb...ab";
            absent_label = "abab...ab for abab...abbb#b...ab";
        } else {
            memset(timed_text.items, 'a', size);
            memset(pattern_bytes, 'a', pattern_size);
            pattern_bytes[pattern_size / 2] = 'b';
            timed_text.items[planted_offset + pattern_size / 2] = 'b';
            found_label = "aaa...a with one b for aa...aba...a";
            absent_label = "aaa...a with one b for aa...aba#a...a";
        }
        SearchTest test;
        timed_test_create(&test, size);
        search_test_cut_evenly(&test, 1000);
        String pattern = {pattern_bytes, pattern_size};
        timed_searches(&test, found_label, pattern, false, planted_offset, planted_offset);
        pattern_bytes[pattern_size / 2 + 2] = '#';
        timed_searches(&test, absent_label, pattern, false, INVALID_OFFSET, INVALID_OFFSET);
        search_test_destroy(&test);
    }
}

// Scans that slide the buffer through every fill size up to its capacity, and to a last fill that
// the end of the range or of the document cuts short, for patterns around the sizes at which the
// first fill reaches the capacity. A search backward or ignoring case copies all it reads, and so
// does every search where the pieces are small.
static void test_buffer_fills() {
    replay_seed = 0;
    replay_round = 0;
    constexpr uint64_t SIZE = 250 * 1024;
    constexpr uint64_t PATTERN_SIZES[] = {
        1, 2, 3, 250, 39739, 39740, 39741, SEARCH_PATTERN_SIZE_LIMIT - 1, SEARCH_PATTERN_SIZE_LIMIT};
    constexpr PieceShape SHAPES[] = {PieceShape::One, PieceShape::Mixed};
    for (PieceShape shape : SHAPES) {
        uint64_t random_state = 61;
        fill_text(timed_text.items, SIZE, TextKind::Words, &random_state);
        SearchTest test;
        search_test_create(&test, {timed_text.items, SIZE}, true);
        search_test_shape(&test, shape, &random_state);
        for (uint64_t pattern_size : PATTERN_SIZES) {
            for (uint32_t direction = 0; direction < 2; direction += 1) {
                bool is_backward = direction == 1;
                // Far from where the scan starts, so that the buffer has grown when the scan gets there.
                uint64_t planted_offset = is_backward ? 5 : SIZE - pattern_size - 7;
                String pattern = {timed_text.items + planted_offset, pattern_size};
                uint64_t far_offset = is_backward ? planted_offset + 1 : planted_offset;
                uint64_t ranges[][2] = {{0, UINT64_MAX},
                                        {is_backward ? planted_offset : 0, is_backward ? SIZE : planted_offset + 1},
                                        {is_backward ? far_offset : 0, is_backward ? SIZE : far_offset},
                                        {1000, 200000},
                                        {100000, SIZE - pattern_size},
                                        {SIZE / 2, SIZE / 2 + 517}};
                for (const uint64_t *range : ranges) {
                    check_search(&test, pattern, EXACT, range[0], range[1], is_backward);
                    check_search(&test, pattern, IGNORING_CASE, range[0], range[1], is_backward);
                }
                if (pattern_size >= 250) {
                    uint64_t found = is_backward ? document_search_backward(&test.document, pattern, EXACT, 0, UINT64_MAX)
                                                 : document_search_forward(&test.document, pattern, IGNORING_CASE, 0, SIZE);
                    CHECK(found == planted_offset);
                }
            }
        }
        search_test_destroy(&test);
    }
}

static const char *const SOURCE_WORDS[] = {
    "static", "const", "uint64_t", "uint32_t", "uint8_t", "return",   "if",      "else",   "while",   "for",     "struct",
    "bool",   "void",  "document", "offset",   "size",    "piece",    "cursor",  "buffer", "pattern", "index",   "count",
    "line",   "start", "end",      "text",     "bytes",   "search",   "forward", "is",     "minimum", "maximum", "nullptr",
    "true",   "false", "break",    "continue", "String",  "Document", "Arena",   "scan",   "data",    "first",   "last",
};
static const char *const SOURCE_MARKS[] = {" ",  " ", " ",   " ",   "_",    "_",   "->", ".", "(",  ")",
                                           ", ", ";", " = ", " + ", " == ", "[0]", " {", "}", "::", " // "};

// Text with the byte statistics of source code: lines of identifiers, keywords and punctuation.
static void fill_source_text(uint8_t *bytes, uint64_t size, uint64_t *random_state) {
    uint64_t offset = 0;
    uint64_t line_size_limit = 0;
    uint64_t line_size = 0;
    while (offset < size) {
        if (line_size >= line_size_limit) {
            uint64_t indent = 4 * (random_next(random_state) % 4);
            bytes[offset] = '\n';
            offset += 1;
            for (uint64_t space = 0; space < indent && offset < size; space += 1, offset += 1) bytes[offset] = ' ';
            line_size_limit = 10 + random_next(random_state) % 90;
            line_size = 0;
            continue;
        }
        uint64_t choice = random_next(random_state);
        String word = string_from_c_string(SOURCE_WORDS[choice % (sizeof(SOURCE_WORDS) / sizeof(SOURCE_WORDS[0]))]);
        String mark = string_from_c_string(SOURCE_MARKS[(choice >> 32) % (sizeof(SOURCE_MARKS) / sizeof(SOURCE_MARKS[0]))]);
        uint64_t word_size = minimum(word.size, size - offset);
        memcpy(bytes + offset, word.data, word_size);
        offset += word_size;
        uint64_t mark_size = minimum(mark.size, size - offset);
        memcpy(bytes + offset, mark.data, mark_size);
        offset += mark_size;
        line_size += word_size + mark_size;
    }
}

// The measurement of the ordinary case: words that a user would search for in a source file, absent
// from the text so that the whole text is passed, while their parts are frequent in it.
static void test_source_text_speed() {
    uint64_t size = timed_text_size(64ull << 20);
    static const char *const ABSENT_WORDS[] = {"document_search_backward", "length", "piece_cursor_seek", "xyz", "q", "e"};
    static const char *const PLANTED_WORD = "document_search_backward";
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        uint64_t random_state = 61;
        fill_source_text(timed_text.items, size, &random_state);
        // 'q' is in none of the words; 'e' is the most frequent letter and is taken out for the search for it.
        for (uint64_t offset = 0; offset < size; offset += 1) {
            if (timed_text.items[offset] == 'e') timed_text.items[offset] = 'o';
        }
        SearchTest test;
        timed_test_create(&test, size);
        if (pass == 1) search_test_cut_evenly(&test, 4096);
        for (const char *word : ABSENT_WORDS) {
            char label[64];
            snprintf(label, sizeof(label), "source text for \"%s\"", word);
            timed_searches(&test, label, string_from_c_string(word), false, INVALID_OFFSET, INVALID_OFFSET);
            timed_searches(&test, label, string_from_c_string(word), true, INVALID_OFFSET, INVALID_OFFSET);
        }
        search_test_destroy(&test);

        String planted = string_from_c_string(PLANTED_WORD);
        uint64_t first_offset = size / 4 + 3;
        uint64_t last_offset = size / 4 * 3 + 1;
        memcpy(timed_text.items + first_offset - 1, " ", 1);
        memcpy(timed_text.items + first_offset, planted.data, planted.size);
        memcpy(timed_text.items + first_offset + planted.size, "(", 1);
        memcpy(timed_text.items + size / 2, planted.data, planted.size);
        memcpy(timed_text.items + size / 2 + planted.size, "s", 1);
        memcpy(timed_text.items + last_offset - 1, ".", 1);
        memcpy(timed_text.items + last_offset, planted.data, planted.size);
        memcpy(timed_text.items + last_offset + planted.size, ";", 1);
        timed_test_create(&test, size);
        if (pass == 1) search_test_cut_evenly(&test, 4096);
        timed_searches(&test, "source text with the word", planted, true, first_offset, last_offset);
        search_test_destroy(&test);
    }
}

static bool text_contains_ignoring_case(String text, String word) {
    for (uint64_t offset = 0; offset + word.size <= text.size; offset += 1) {
        uint64_t index = 0;
        while (index < word.size && oracle_fold(text.data[offset + index]) == oracle_fold(word.data[index])) index += 1;
        if (index == word.size) return true;
    }
    return false;
}

// The same measurement on real source code: a file of this repository, repeated.
static void test_repository_source_speed() {
    static const char *const WORDS[] = {"document_search_backward", "viewport", "length", "theme", "glyph_atlas"};
    Arena arena = arena_create(8ull << 20);
    String file;
    test_file_read(string_literal("src/text/document.cpp"), &arena, &file);
    uint8_t *doubled = file.data == nullptr ? nullptr : arena_allocate(&arena, file.size * 2, 1);
    if (doubled == nullptr || file.size == 0) {
        printf("src/text/document.cpp cannot be read: ordinary text is not measured\n");
        arena_destroy(&arena);
        return;
    }
    memcpy(doubled, file.data, file.size);
    memcpy(doubled + file.size, file.data, file.size);
    uint64_t size = timed_text_size(64ull << 20);
    fill_repeated(timed_text.items, size, file);
    is_text_ordinary = true;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        SearchTest test;
        timed_test_create(&test, size);
        if (pass == 1) search_test_cut_evenly(&test, 4096);
        for (const char *word_text : WORDS) {
            String word = string_from_c_string(word_text);
            if (text_contains_ignoring_case({doubled, file.size * 2}, word)) continue;
            char label[64];
            snprintf(label, sizeof(label), "document.cpp for \"%s\"", word_text);
            timed_searches(&test, label, word, false, INVALID_OFFSET, INVALID_OFFSET);
        }
        search_test_destroy(&test);
    }
    is_text_ordinary = false;
    arena_destroy(&arena);
}

static double nanoseconds_per_pattern_byte;

// What a call costs beside the bytes it passes: a match right at the start of the range. With a
// pattern at the size limit in one piece, nearly all of it is preparing the pattern.
static void test_call_cost() {
    uint64_t size = 1ull << 20;
    uint64_t random_state = 71;
    fill_source_text(timed_text.items, size, &random_state);
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        SearchTest test;
        timed_test_create(&test, size);
        if (pass == 1) search_test_fragment(&test, 0, size, 1, 1, &random_state);
        for (uint64_t pattern_size : PATHOLOGICAL_PATTERN_SIZES) {
            uint64_t match_offset = size / 2;
            String pattern = {timed_text.items + match_offset, pattern_size};
            uint64_t call_count = scaled(IS_OPTIMIZED_BUILD ? 200 : 40);
            for (uint32_t variant = 0; variant < 4; variant += 1) {
                SearchOptions options = {(variant & 1) == 0, false};
                uint64_t start_time = time_now_nanoseconds();
                for (uint64_t call = 0; call < call_count; call += 1) {
                    uint64_t found =
                        (variant & 2) == 0
                            ? document_search_forward(&test.document, pattern, options, match_offset, UINT64_MAX)
                            : document_search_backward(&test.document, pattern, options, 0, match_offset + 1);
                    CHECK(found == match_offset);
                }
                double nanoseconds_per_call = (double)(time_now_nanoseconds() - start_time) / (double)call_count;
                if (pass == 0 && variant == 0 && pattern_size == SEARCH_PATTERN_SIZE_LIMIT) {
                    nanoseconds_per_pattern_byte = nanoseconds_per_call / (double)pattern_size;
                }
            }
        }
        search_test_destroy(&test);
    }
}

int32_t main() {
    timed_text = array_create<uint8_t>(TIMED_TEXT_SIZE_LIMIT);
    test_empty_and_refused_input();
    test_ranges();
    test_match_conditions();
    test_match_end_near_document_end();
    test_random_one_piece();
    test_random_many_pieces();
    test_random_large();
    test_repeated_byte();
    test_candidates_everywhere();
    test_periodic_against_oracle();
    test_periodic_mismatch();
    test_large_pattern_in_many_pieces();
    test_buffer_fills();
    test_source_text_speed();
    test_repository_source_speed();
    test_call_cost();
    array_destroy(&timed_text);
    printf("searches compared with the oracle: %llu with a match, %llu without\n", (unsigned long long)found_count,
           (unsigned long long)not_found_count);
    // The numbers that text/search.h quotes.
    if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) {
        static const char *const VARIANT_NAMES[] = {"forward", "forward ignoring case", "backward",
                                                    "backward ignoring case"};
        for (uint32_t variant = 0; variant < 4 && ordinary_text_speeds[variant].fastest > 0; variant += 1) {
            printf("ordinary text, %s: %.1f to %.1f GB/s\n", VARIANT_NAMES[variant],
                   ordinary_text_speeds[variant].slowest / 1024, ordinary_text_speeds[variant].fastest / 1024);
        }
        printf("preparing a pattern: %.1f ns per byte\n", nanoseconds_per_pattern_byte);
        printf("slowest pathological search: %.0f MB/s (%s)\n", slowest_megabytes_per_second, slowest_label);
    }
    return test_finish("text_search");
}
