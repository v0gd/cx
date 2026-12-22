#include "test.h"

#include "text/document.h"
#include "base/string.h"
#include "text/search.h"
#include "text/unicode.h"

#include <atomic>
#include <cstdio>
#include <cerrno>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

// The model is written from text/search.h alone: its own UTF-8 decoder (by the value ranges of the
// code points, not by the ranges of the second byte), a table of the offsets at which a decoding
// step begins, and a comparison at every offset.

static bool model_decode(const uint8_t *data, uint64_t available_size, uint32_t *code_point, uint64_t *size) {
    *code_point = 0;
    *size = 1;
    uint8_t first = data[0];
    if (first < 0x80) {
        *code_point = first;
        return true;
    }
    uint64_t expected_size = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : first >= 0xC0 ? 2 : 0;
    if (expected_size == 0 || first >= 0xF8 || expected_size > available_size) return false;
    uint32_t value = first & (0xFFu >> (expected_size + 1));
    for (uint64_t index = 1; index < expected_size; index += 1) {
        if (data[index] < 0x80 || data[index] > 0xBF) return false;
        value = (value << 6) | (data[index] & 0x3Fu);
    }
    constexpr uint32_t SMALLEST_OF_SIZE[5] = {0, 0, 0x80, 0x800, 0x10000};
    if (value < SMALLEST_OF_SIZE[expected_size] || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) return false;
    *code_point = value;
    *size = expected_size;
    return true;
}

static bool model_is_word(const uint8_t *data, uint64_t available_size) {
    uint32_t code_point;
    uint64_t size;
    return model_decode(data, available_size, &code_point, &size) && code_point_class(code_point) == CodePointClass::Word;
}

static uint8_t model_fold(uint8_t byte) {
    return byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + ('a' - 'A')) : byte;
}

struct ModelText {
    String text;
    uint8_t *folded_text;
    uint8_t *is_step_start;    // text.size + 1 entries
    uint8_t *is_word_at;       // the step that begins at the offset is a code point of class Word
    uint8_t *is_word_before;   // the step that ends at the offset is one
    // Filled by model_find_matches for one pattern and one set of options.
    uint8_t *is_match;         // text.size + 1 entries
    uint64_t *match_at_or_behind;   // text.size + 2 entries; the last is INVALID_OFFSET
    uint64_t *match_at_or_before;   // text.size + 1 entries
};

static void model_text_create(ModelText *model, String text, Arena *arena) {
    *model = {};
    model->text = text;
    model->folded_text = arena_allocate_array<uint8_t>(arena, text.size + 1);
    for (uint64_t index = 0; index < text.size; index += 1) model->folded_text[index] = model_fold(text.data[index]);
    model->is_step_start = arena_allocate_array<uint8_t>(arena, text.size + 1);
    model->is_word_at = arena_allocate_array<uint8_t>(arena, text.size + 1);
    model->is_word_before = arena_allocate_array<uint8_t>(arena, text.size + 1);
    model->is_match = arena_allocate_array<uint8_t>(arena, text.size + 1);
    model->match_at_or_behind = arena_allocate_array<uint64_t>(arena, text.size + 2);
    model->match_at_or_before = arena_allocate_array<uint64_t>(arena, text.size + 1);
    memset(model->is_step_start, 0, text.size + 1);
    memset(model->is_word_at, 0, text.size + 1);
    memset(model->is_word_before, 0, text.size + 1);
    uint64_t offset = 0;
    while (offset < text.size) {
        uint32_t code_point;
        uint64_t size;
        model_decode(text.data + offset, text.size - offset, &code_point, &size);
        bool is_word = model_is_word(text.data + offset, text.size - offset);
        model->is_step_start[offset] = 1;
        model->is_word_at[offset] = is_word;
        model->is_word_before[offset + size] = is_word;
        offset += size;
    }
    model->is_step_start[text.size] = 1;
}

static void model_find_matches(ModelText *model, String pattern, SearchOptions options) {
    String text = model->text;
    bool is_first_word = false;
    bool is_last_word = false;
    uint64_t offset = 0;
    while (offset < pattern.size) {
        uint32_t code_point;
        uint64_t size;
        model_decode(pattern.data + offset, pattern.size - offset, &code_point, &size);
        is_last_word = model_is_word(pattern.data + offset, pattern.size - offset);
        if (offset == 0) is_first_word = is_last_word;
        offset += size;
    }
    static uint8_t folded_pattern[SEARCH_PATTERN_SIZE_LIMIT];
    bool is_pattern_accepted = pattern.size >= 1 && pattern.size <= SEARCH_PATTERN_SIZE_LIMIT;
    const uint8_t *compared_text = text.data;
    const uint8_t *compared_pattern = pattern.data;
    if (is_pattern_accepted && !options.is_case_sensitive) {
        for (uint64_t index = 0; index < pattern.size; index += 1) folded_pattern[index] = model_fold(pattern.data[index]);
        compared_text = model->folded_text;
        compared_pattern = folded_pattern;
    }
    for (uint64_t start = 0; start <= text.size; start += 1) {
        bool is_match = is_pattern_accepted && pattern.size <= text.size - start;
        is_match = is_match && model->is_step_start[start] && model->is_step_start[start + pattern.size];
        is_match = is_match && memcmp(compared_text + start, compared_pattern, pattern.size) == 0;
        if (is_match && options.is_whole_word) {
            if (is_first_word && model->is_word_before[start]) is_match = false;
            if (is_last_word && model->is_word_at[start + pattern.size]) is_match = false;
        }
        model->is_match[start] = is_match;
    }
    model->match_at_or_behind[text.size + 1] = INVALID_OFFSET;
    for (uint64_t start = text.size + 1; start-- > 0;) {
        model->match_at_or_behind[start] = model->is_match[start] ? start : model->match_at_or_behind[start + 1];
    }
    for (uint64_t start = 0; start <= text.size; start += 1) {
        model->match_at_or_before[start] = model->is_match[start] ? start
                                           : start == 0           ? INVALID_OFFSET
                                                                  : model->match_at_or_before[start - 1];
    }
}

static uint64_t model_search_forward(const ModelText *model, uint64_t start_offset, uint64_t end_offset) {
    if (start_offset >= end_offset || start_offset > model->text.size) return INVALID_OFFSET;
    uint64_t match = model->match_at_or_behind[start_offset];
    return match < end_offset ? match : INVALID_OFFSET;
}

static uint64_t model_search_backward(const ModelText *model, uint64_t start_offset, uint64_t end_offset) {
    if (start_offset >= end_offset || start_offset > model->text.size) return INVALID_OFFSET;
    uint64_t match = model->match_at_or_before[minimum(end_offset - 1, model->text.size)];
    return match != INVALID_OFFSET && match >= start_offset ? match : INVALID_OFFSET;
}

// Memory that ends (or begins) at an inaccessible page, so that a read past the text faults in every
// run and not only under Guard Malloc.
struct FencedMemory {
    uint8_t *mapping;
    uint64_t mapping_size;
    uint8_t *data;
};

static FencedMemory fenced_memory_create(uint64_t size, bool is_fence_behind) {
    uint64_t page_size = memory_round_up_to_page(1);
    uint64_t data_size = memory_round_up_to_page(maximum(size, (uint64_t)1));
    FencedMemory memory = {};
    memory.mapping_size = data_size + 2 * page_size;
    memory.mapping = (uint8_t *)mmap(nullptr, memory.mapping_size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ASSERT(memory.mapping != MAP_FAILED);
    ASSERT(mprotect(memory.mapping + page_size, data_size, PROT_READ | PROT_WRITE) == 0);
    memory.data = is_fence_behind ? memory.mapping + page_size + data_size - size : memory.mapping + page_size;
    return memory;
}

static void fenced_memory_destroy(FencedMemory *memory) {
    if (memory->mapping != nullptr) munmap(memory->mapping, memory->mapping_size);
    *memory = {};
}

// A document with the content `text` whose pieces end at `cuts` (ascending, inside the text, without
// duplicates). `is_added[i]` says which store piece i reads; the original store holds other bytes
// wherever the document does not read it, so that a read from the wrong store or past a piece shows.
struct CutDocument {
    Document document;
    FencedMemory original;
};

static void cut_document_create(CutDocument *cut_document, String text, const uint64_t *cuts, uint64_t cut_count,
                                const uint8_t *is_added, bool is_fence_behind, Arena *scratch) {
    uint64_t scratch_used_size = scratch->used_size;
    uint64_t piece_count = text.size == 0 ? 0 : cut_count + 1;
    // Between two pieces of the original store lies one byte that is removed again; an added piece
    // has as many bytes there as it is long.
    uint64_t original_size = 0;
    for (uint64_t piece = 0; piece < piece_count; piece += 1) {
        uint64_t piece_start = piece == 0 ? 0 : cuts[piece - 1];
        uint64_t piece_end = piece == cut_count ? text.size : cuts[piece];
        ASSERT(piece_end > piece_start);
        original_size += piece_end - piece_start;
        if (piece > 0 && !is_added[piece] && !is_added[piece - 1]) original_size += 1;
    }
    *cut_document = {};
    cut_document->original = fenced_memory_create(original_size, is_fence_behind);
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(scratch, 2 * piece_count + 1);
    uint64_t edit_count = 0;
    uint64_t original_offset = 0;
    for (uint64_t piece = 0; piece < piece_count; piece += 1) {
        uint64_t piece_start = piece == 0 ? 0 : cuts[piece - 1];
        uint64_t piece_end = piece == cut_count ? text.size : cuts[piece];
        uint64_t piece_size = piece_end - piece_start;
        if (piece > 0 && !is_added[piece] && !is_added[piece - 1]) {
            cut_document->original.data[original_offset] = '#';
            edits[edit_count++] = {original_offset, 1, {}};
            original_offset += 1;
        }
        if (is_added[piece]) {
            for (uint64_t index = 0; index < piece_size; index += 1) {
                cut_document->original.data[original_offset + index] = (uint8_t)(text.data[piece_start + index] ^ 0x20);
            }
            edits[edit_count++] = {original_offset, piece_size, {text.data + piece_start, piece_size}};
        } else {
            memcpy(cut_document->original.data + original_offset, text.data + piece_start, piece_size);
        }
        original_offset += piece_size;
    }
    ASSERT(original_offset == original_size);
    ASSERT(document_create(&cut_document->document, {cut_document->original.data, original_size}, 0, nullptr));
    // From the last edit to the first, one call each: an added piece then never continues the
    // bytes of the piece in front of it in the added store, and so the two stay two pieces.
    for (uint64_t edit = edit_count; edit-- > 0;)
        ASSERT(document_apply_edits(&cut_document->document, &edits[edit], 1, edit));
    ASSERT(cut_document->document.size == text.size);
    ASSERT(cut_document->document.piece_count == piece_count);
    arena_rewind(scratch, scratch_used_size);
}

static void cut_document_destroy(CutDocument *cut_document) {
    document_destroy(&cut_document->document);
    fenced_memory_destroy(&cut_document->original);
}

#ifdef NDEBUG
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

// Round counts are written for the optimized build.
static uint64_t scaled(uint64_t count) {
    if (memory_is_guarded()) return maximum<uint64_t>(count / 16, 1);
    return IS_OPTIMIZED_BUILD ? count : maximum<uint64_t>(count / 4, 1);
}

static uint64_t reported_mismatch_count;

static void report_mismatch(const char *what, const Document *document, String pattern, SearchOptions options,
                            uint64_t start_offset, uint64_t end_offset, uint64_t expected, uint64_t actual) {
    reported_mismatch_count += 1;
    if (reported_mismatch_count > 20) return;
    fprintf(stderr,
            "  %s: case %d, word %d, text size %llu, pieces %llu, pattern size %llu, range [%llu, %llu): expected %lld, "
            "found %lld\n",
            what, options.is_case_sensitive ? 1 : 0, options.is_whole_word ? 1 : 0, (unsigned long long)document->size,
            (unsigned long long)document->piece_count, (unsigned long long)pattern.size, (unsigned long long)start_offset,
            (unsigned long long)end_offset, (long long)expected, (long long)actual);
    if (document->size <= 64 && pattern.size <= 64) {
        uint8_t text[64];
        document_read(document, 0, text, document->size);
        fprintf(stderr, "    text:");
        for (uint64_t index = 0; index < document->size; index += 1) fprintf(stderr, " %02X", text[index]);
        fprintf(stderr, "\n    pattern:");
        for (uint64_t index = 0; index < pattern.size; index += 1) fprintf(stderr, " %02X", pattern.data[index]);
        fprintf(stderr, "\n");
    }
}

// Both directions over one range, for the pattern and the options that model_find_matches was given.
static void check_range(const Document *document, const ModelText *model, String pattern, SearchOptions options,
                        uint64_t start_offset, uint64_t end_offset) {
    uint64_t expected_forward = model_search_forward(model, start_offset, end_offset);
    uint64_t actual_forward = document_search_forward(document, pattern, options, start_offset, end_offset);
    CHECK(actual_forward == expected_forward);
    if (actual_forward != expected_forward) {
        report_mismatch("forward", document, pattern, options, start_offset, end_offset, expected_forward, actual_forward);
    }
    uint64_t expected_backward = model_search_backward(model, start_offset, end_offset);
    uint64_t actual_backward = document_search_backward(document, pattern, options, start_offset, end_offset);
    CHECK(actual_backward == expected_backward);
    if (actual_backward != expected_backward) {
        report_mismatch("backward", document, pattern, options, start_offset, end_offset, expected_backward,
                        actual_backward);
    }
}

constexpr uint64_t FAR_OFFSETS[] = {UINT64_MAX, UINT64_MAX - 1, 1ull << 63, 1ull << 32, (1ull << 32) - 1};

// Every range of the text, also inverted and reaching past its end, with all four sets of options.
static void check_every_range(const Document *document, ModelText *model, String pattern) {
    uint64_t size = model->text.size;
    for (uint32_t variant = 0; variant < 4; variant += 1) {
        SearchOptions options = {(variant & 1) != 0, (variant & 2) != 0};
        model_find_matches(model, pattern, options);
        for (uint64_t start_offset = 0; start_offset <= size + 2; start_offset += 1) {
            for (uint64_t end_offset = 0; end_offset <= size + 2; end_offset += 1) {
                check_range(document, model, pattern, options, start_offset, end_offset);
            }
            for (uint64_t far_offset : FAR_OFFSETS) {
                check_range(document, model, pattern, options, start_offset, far_offset);
                check_range(document, model, pattern, options, far_offset, start_offset);
            }
        }
    }
}

// The whole text, ranges that end or start at a match, and random ranges, with all four sets of options.
static void check_some_ranges(const Document *document, ModelText *model, String pattern, uint64_t range_count,
                              uint64_t *random_state) {
    uint64_t size = model->text.size;
    for (uint32_t variant = 0; variant < 4; variant += 1) {
        SearchOptions options = {(variant & 1) != 0, (variant & 2) != 0};
        model_find_matches(model, pattern, options);
        check_range(document, model, pattern, options, 0, UINT64_MAX);
        check_range(document, model, pattern, options, 0, size);
        uint64_t first_match = model->match_at_or_behind[0];
        uint64_t last_match = model->match_at_or_before[size];
        if (first_match != INVALID_OFFSET) {
            check_range(document, model, pattern, options, first_match, first_match + 1);
            check_range(document, model, pattern, options, first_match + 1, UINT64_MAX);
            check_range(document, model, pattern, options, 0, first_match);
            check_range(document, model, pattern, options, 0, last_match);
            check_range(document, model, pattern, options, last_match, last_match + 1);
            check_range(document, model, pattern, options, last_match + 1, UINT64_MAX);
        }
        for (uint64_t range = 0; range < range_count; range += 1) {
            uint64_t first = random_next(random_state) % (size + 2);
            uint64_t second = random_next(random_state) % (size + 2);
            if (range % 4 == 0) second = first + random_next(random_state) % 4;
            if (range % 16 == 1) second = FAR_OFFSETS[random_next(random_state) % 5];
            check_range(document, model, pattern, options, first, second);
        }
    }
}

enum struct Alphabet : uint8_t {
    TwoLetters,
    BothCases,      // ASCII letters of both cases, the neighbours of the letters, '_' and separators
    CaseBits,       // bytes that differ in the case bit only, in and outside ASCII
    Utf8,           // code points of one to four bytes and of every class
    InvalidUtf8,    // lead and continuation bytes in any order
    Mixed,          // valid code points with invalid bytes among them
};
constexpr Alphabet ALPHABETS[] = {Alphabet::TwoLetters, Alphabet::BothCases,   Alphabet::CaseBits,
                                  Alphabet::Utf8,       Alphabet::InvalidUtf8, Alphabet::Mixed};

// clang-format off
static const char *const VALID_UNITS[] = {
    "a", "A", "z", "_", " ", "-", "7", "\n",
    "\xC3\xA9", "\xC3\x89", "\xC3\xA3", "\xC2\xA0", "\xCC\x81", "\xDF\xBF",
    "\xE2\x82\xAC", "\xE4\xB8\xAD", "\xE0\xA0\x80", "\xEF\xBF\xBD", "\xE2\x80\x8B", "\xED\x9F\xBF",
    "\xF0\x9F\x98\x80", "\xF0\x90\x90\x80", "\xF4\x8F\xBF\xBF", "\xF0\xA0\x80\x80",
};
// Cut sequences, overlong forms, surrogates, values above U+10FFFF, bytes that are never valid.
static const char *const INVALID_UNITS[] = {
    "\x80", "\xBF", "\xA9", "\xC3", "\xE2", "\xF0", "\xE2\x82", "\xF0\x9F", "\xF0\x9F\x98", "\xC0\xAF", "\xC1\xBF",
    "\xE0\x9F\xBF", "\xF0\x8F\xBF\xBF", "\xED\xA0\x80", "\xED\xBF\xBF", "\xF4\x90\x80\x80", "\xF5\x80\x80\x80",
    "\xFF", "\xFE", "\xF8\x88\x80\x80\x80", "\x80\x80\x80\x80", "\xE2\xC3\xA9", "\xF0\x9F\xE2\x82\xAC",
};
// clang-format on

static void fill_text(uint8_t *bytes, uint64_t size, Alphabet alphabet, uint64_t *random_state) {
    static const uint8_t BOTH_CASES[] = "aAbBzZ@`[{_ .\n";
    static const uint8_t CASE_BITS[] = {'A',  'a',  'Z',  'z',  '@',  '`',  '[', '{',
                                        0xC3, 0xE3, 0x89, 0xA9, 0x83, 0xA3, '1', 0x11};
    static const uint8_t LOOSE[] = {0x80, 0xBF, 0xA9, 0xC3, 0xE2, 0x82, 0xAC, 0xF0, 0x9F,
                                    0x98, 0xED, 0xA0, 0xC0, 0xF4, 0x90, 'a',  ' '};
    uint64_t offset = 0;
    while (offset < size) {
        uint64_t random = random_next(random_state);
        String unit = {};
        uint8_t byte = 0;
        switch (alphabet) {
        case Alphabet::TwoLetters: byte = random % 3 == 0 ? 'b' : 'a'; break;
        case Alphabet::BothCases: byte = BOTH_CASES[random % (sizeof(BOTH_CASES) - 1)]; break;
        case Alphabet::CaseBits: byte = CASE_BITS[random % sizeof(CASE_BITS)]; break;
        case Alphabet::InvalidUtf8: byte = LOOSE[random % sizeof(LOOSE)]; break;
        case Alphabet::Utf8:
            unit = string_from_c_string(VALID_UNITS[random % (sizeof(VALID_UNITS) / sizeof(VALID_UNITS[0]))]);
            break;
        case Alphabet::Mixed:
            unit = (random >> 32) % 4 == 0
                       ? string_from_c_string(INVALID_UNITS[random % (sizeof(INVALID_UNITS) / sizeof(INVALID_UNITS[0]))])
                       : string_from_c_string(VALID_UNITS[random % (sizeof(VALID_UNITS) / sizeof(VALID_UNITS[0]))]);
            break;
        }
        if (unit.size == 0) unit = {&byte, 1};
        // A unit that does not fit is cut, which leaves a truncated sequence at the end of the text.
        uint64_t unit_size = minimum(unit.size, size - offset);
        memcpy(bytes + offset, unit.data, unit_size);
        offset += unit_size;
    }
}

static uint8_t toggle_case_bit(uint8_t byte) {
    return (uint8_t)(byte ^ 0x20);
}

// A slice of the text, which may start and end inside code points, or random bytes of the alphabet;
// then possibly one byte replaced, and possibly the case bit toggled in letters or in any byte.
static String random_pattern(String text, Alphabet alphabet, uint64_t size_limit, uint8_t *bytes, uint64_t *random_state) {
    uint64_t size = 1 + random_next(random_state) % size_limit;
    if (random_next(random_state) % 3 == 0) size = 1 + random_next(random_state) % minimum<uint64_t>(size_limit, 3);
    if (text.size > 0 && random_next(random_state) % 6 != 0) {
        size = minimum(size, text.size);
        memcpy(bytes, text.data + random_next(random_state) % (text.size - size + 1), size);
    } else {
        fill_text(bytes, size, alphabet, random_state);
    }
    if (random_next(random_state) % 4 == 0) fill_text(bytes + random_next(random_state) % size, 1, alphabet, random_state);
    uint64_t toggle_kind = random_next(random_state) % 6;
    for (uint64_t index = 0; index < size && toggle_kind < 2; index += 1) {
        bool is_letter = (bytes[index] | 0x20) >= 'a' && (bytes[index] | 0x20) <= 'z';
        if ((is_letter || toggle_kind == 1) && random_next(random_state) % 2 == 0)
            bytes[index] = toggle_case_bit(bytes[index]);
    }
    return {bytes, size};
}

enum struct PieceShape : uint8_t {
    One,
    SingleBytes,   // one byte per piece, the stores alternating
    SingleAdded,   // one byte per piece, all in the added store
    Small,         // 1 to 5 bytes per piece
    Random,        // 1 to 600 bytes per piece
    Threshold,     // pieces around `threshold_size`, single bytes and small pieces between some of them
};
constexpr PieceShape PIECE_SHAPES[] = {PieceShape::One, PieceShape::SingleBytes, PieceShape::SingleAdded, PieceShape::Small,
                                       PieceShape::Random};

static void shaped_document_create(CutDocument *cut_document, String text, PieceShape shape, uint64_t threshold_size,
                                   bool is_fence_behind, Arena *scratch, uint64_t *random_state) {
    uint64_t scratch_used_size = scratch->used_size;
    uint64_t *cuts = arena_allocate_array<uint64_t>(scratch, text.size + 1);
    uint8_t *is_added = arena_allocate_array<uint8_t>(scratch, text.size + 1);
    uint64_t cut_count = 0;
    uint64_t offset = 0;
    for (;;) {
        uint64_t piece_size = text.size;
        if (shape == PieceShape::SingleBytes || shape == PieceShape::SingleAdded) piece_size = 1;
        if (shape == PieceShape::Small) piece_size = 1 + random_next(random_state) % 5;
        if (shape == PieceShape::Random) piece_size = 1 + random_next(random_state) % (random_next(random_state) % 600 + 1);
        if (shape == PieceShape::Threshold) {
            piece_size = random_next(random_state) % 3 == 0 ? 1 + random_next(random_state) % 6
                                                            : threshold_size - 3 + random_next(random_state) % 7;
        }
        is_added[cut_count] = shape == PieceShape::SingleBytes ? cut_count % 2 : random_next(random_state) % 2;
        if (shape == PieceShape::SingleAdded) is_added[cut_count] = 1;
        if (shape == PieceShape::One) is_added[cut_count] = 0;
        offset += piece_size;
        if (offset >= text.size) break;
        cuts[cut_count++] = offset;
    }
    cut_document_create(cut_document, text, cuts, cut_count, is_added, is_fence_behind, scratch);
    arena_rewind(scratch, scratch_used_size);
}

// Small texts over every alphabet in every piece shape: every range, with patterns of one to three
// bytes and longer ones.
static void test_every_range_of_small_texts(Arena *arena) {
    uint64_t random_state = 20261221;
    uint8_t text_bytes[32];
    uint8_t pattern_bytes[32];
    uint64_t round_count = scaled(60);
    for (uint64_t round = 0; round < round_count; round += 1) {
        for (Alphabet alphabet : ALPHABETS) {
            uint64_t text_size = random_next(&random_state) % 25;
            fill_text(text_bytes, text_size, alphabet, &random_state);
            String text = {text_bytes, text_size};
            for (PieceShape shape : PIECE_SHAPES) {
                uint64_t arena_used_size = arena->used_size;
                CutDocument cut_document;
                shaped_document_create(&cut_document, text, shape, 0, round % 2 == 0, arena, &random_state);
                ModelText model;
                model_text_create(&model, text, arena);
                for (uint32_t pattern_index = 0; pattern_index < 3; pattern_index += 1) {
                    String pattern =
                        random_pattern(text, alphabet, pattern_index == 0 ? 3 : 9, pattern_bytes, &random_state);
                    check_every_range(&cut_document.document, &model, pattern);
                }
                cut_document_destroy(&cut_document);
                arena_rewind(arena, arena_used_size);
            }
        }
    }
}

// Texts that take several fills of the buffer, in every piece shape and with pieces around the size
// from which a piece is read in place (4095 bytes more than the pattern is long).
static void test_random_texts(Arena *arena) {
    uint64_t random_state = 77;
    constexpr uint64_t TEXT_SIZE_LIMIT = 20000;
    FencedMemory pattern_memory = fenced_memory_create(1024, true);
    uint64_t round_count = scaled(40);
    for (uint64_t round = 0; round < round_count; round += 1) {
        for (Alphabet alphabet : ALPHABETS) {
            uint64_t arena_used_size = arena->used_size;
            uint64_t text_size = random_next(&random_state) % TEXT_SIZE_LIMIT;
            if (round % 4 == 0) text_size = 400 + random_next(&random_state) % 1400;
            uint8_t *text_bytes = arena_allocate_array<uint8_t>(arena, text_size + 1);
            fill_text(text_bytes, text_size, alphabet, &random_state);
            String text = {text_bytes, text_size};
            uint64_t pattern_size_limit = 1 + random_next(&random_state) % (round % 3 == 0 ? 600 : 12);
            PieceShape shape = round % 2 == 0 ? PieceShape::Threshold : PIECE_SHAPES[random_next(&random_state) % 5];
            CutDocument cut_document;
            shaped_document_create(&cut_document, text, shape, 4095 + pattern_size_limit, round % 3 == 0, arena,
                                   &random_state);
            ModelText model;
            model_text_create(&model, text, arena);
            for (uint32_t pattern_index = 0; pattern_index < 8; pattern_index += 1) {
                // Against the fence at its end or at its start.
                uint8_t *pattern_bytes = pattern_memory.data;
                String pattern = random_pattern(text, alphabet, pattern_size_limit, pattern_bytes, &random_state);
                if (pattern_index % 2 == 0) {
                    pattern_bytes = pattern_memory.data + 1024 - pattern.size;
                    memmove(pattern_bytes, pattern.data, pattern.size);
                    pattern.data = pattern_bytes;
                }
                check_some_ranges(&cut_document.document, &model, pattern, 12, &random_state);
            }
            cut_document_destroy(&cut_document);
            arena_rewind(arena, arena_used_size);
        }
    }
    fenced_memory_destroy(&pattern_memory);
}

// The patterns on which the two-way algorithm is delicate: where the critical offset lies at an end
// of the pattern, where the period is close to half the size, where the pattern has many borders.
enum struct PatternFamily : uint8_t {
    RepeatedByte,
    RepeatedPair,
    RunThenOther,   // a^n b
    OtherThenRun,   // b a^n
    RunOtherRun,    // a^n b a^n
    Fibonacci,
    ThueMorse,
    HalfPeriod,     // a random unit repeated to two units and up to two bytes less or more
    HalfPeriodBroken,
};
constexpr PatternFamily PATTERN_FAMILIES[] = {
    PatternFamily::RepeatedByte, PatternFamily::RepeatedPair, PatternFamily::RunThenOther,
    PatternFamily::OtherThenRun, PatternFamily::RunOtherRun,  PatternFamily::Fibonacci,
    PatternFamily::ThueMorse,    PatternFamily::HalfPeriod,   PatternFamily::HalfPeriodBroken,
};

static void fill_family_pattern(uint8_t *bytes, uint64_t size, PatternFamily family, uint64_t *random_state) {
    memset(bytes, 'a', size);
    switch (family) {
    case PatternFamily::RepeatedByte: break;
    case PatternFamily::RepeatedPair:
        for (uint64_t index = 1; index < size; index += 2) bytes[index] = 'b';
        break;
    case PatternFamily::RunThenOther: bytes[size - 1] = 'b'; break;
    case PatternFamily::OtherThenRun: bytes[0] = 'b'; break;
    case PatternFamily::RunOtherRun: bytes[size / 2] = 'b'; break;
    case PatternFamily::Fibonacci: {
        uint64_t filled_size = 1;
        uint64_t previous_size = 1;
        if (size > 1) {
            bytes[1] = 'b';
            filled_size = 2;
        }
        while (filled_size < size) {
            uint64_t copied_size = minimum(previous_size, size - filled_size);
            memcpy(bytes + filled_size, bytes, copied_size);
            previous_size = filled_size;
            filled_size += copied_size;
        }
        break;
    }
    case PatternFamily::ThueMorse:
        for (uint64_t index = 0; index < size; index += 1) bytes[index] = __builtin_popcountll(index) % 2 == 0 ? 'a' : 'b';
        break;
    case PatternFamily::HalfPeriod:
    case PatternFamily::HalfPeriodBroken: {
        uint64_t unit_size = (size + random_next(random_state) % 5) / 2;
        unit_size = clamp<uint64_t>(unit_size, 1, size);
        for (uint64_t index = 0; index < size; index += 1) {
            bytes[index] = index < unit_size ? (uint8_t)('a' + random_next(random_state) % 2) : bytes[index - unit_size];
        }
        if (family == PatternFamily::HalfPeriodBroken) {
            uint64_t index = random_next(random_state) % size;
            bytes[index] = bytes[index] == 'a' ? 'b' : 'a';
        }
        break;
    }
    }
}

// A text made of the pattern, of its parts and of near copies, so that matches overlap and nearly
// every candidate fails late.
static void fill_text_around_pattern(uint8_t *bytes, uint64_t size, String pattern, uint64_t *random_state) {
    uint64_t offset = 0;
    while (offset < size) {
        uint64_t part_start = 0;
        uint64_t part_size = pattern.size;
        uint64_t kind = random_next(random_state) % 8;
        if (kind == 0) part_size = 1 + random_next(random_state) % pattern.size;
        if (kind == 1) part_start = random_next(random_state) % pattern.size;
        if (kind == 2) part_size = 1;
        part_size = minimum(minimum(part_size, pattern.size - part_start), size - offset);
        memcpy(bytes + offset, pattern.data + part_start, part_size);
        if (kind == 3) bytes[offset + random_next(random_state) % part_size] ^= 'a' ^ 'b';
        if (kind == 4) bytes[offset + random_next(random_state) % part_size] ^= 0x20;
        if (kind == 2) bytes[offset] = (uint8_t)("abAB "[random_next(random_state) % 5]);
        offset += part_size;
    }
}

static void test_delicate_patterns(Arena *arena) {
    uint64_t random_state = 4711;
    static uint8_t pattern_bytes[SEARCH_PATTERN_SIZE_LIMIT + 1];
    // Every range of small texts.
    for (PatternFamily family : PATTERN_FAMILIES) {
        for (uint64_t pattern_size = 1; pattern_size <= 13; pattern_size += 1) {
            for (uint64_t round = 0; round < scaled(3); round += 1) {
                uint64_t arena_used_size = arena->used_size;
                fill_family_pattern(pattern_bytes, pattern_size, family, &random_state);
                uint64_t text_size = pattern_size + random_next(&random_state) % 28;
                uint8_t *text_bytes = arena_allocate_array<uint8_t>(arena, text_size);
                fill_text_around_pattern(text_bytes, text_size, {pattern_bytes, pattern_size}, &random_state);
                CutDocument cut_document;
                shaped_document_create(&cut_document, {text_bytes, text_size}, PIECE_SHAPES[random_next(&random_state) % 4],
                                       0, round % 2 == 0, arena, &random_state);
                ModelText model;
                model_text_create(&model, {text_bytes, text_size}, arena);
                check_every_range(&cut_document.document, &model, {pattern_bytes, pattern_size});
                cut_document_destroy(&cut_document);
                arena_rewind(arena, arena_used_size);
            }
        }
    }
    // Texts of several buffer fills, with patterns up to the size from which the buffer is filled
    // to its capacity at once (40700) and of the size limit and one more. The model compares up to
    // the whole pattern at every offset of these texts, so the large patterns get short texts and,
    // outside the optimized build, each family only some of them.
    constexpr uint64_t PATTERN_SIZES[] = {14,  15,   16,   17,   31,    32,    33,    63,    64,    100,   255,   256,  257,
                                          508, 1000, 4093, 4096, 16383, 40695, 40696, 40697, 65534, 65535, 65536, 65537};
    uint64_t large_pattern_count = 0;
    for (PatternFamily family : PATTERN_FAMILIES) {
        for (uint64_t pattern_size : PATTERN_SIZES) {
            bool is_large = pattern_size > 5000;
            large_pattern_count += is_large ? 1 : 0;
            if (is_large && !IS_OPTIMIZED_BUILD && large_pattern_count % (memory_is_guarded() ? 13 : 5) != 0) continue;
            uint64_t arena_used_size = arena->used_size;
            fill_family_pattern(pattern_bytes, pattern_size, family, &random_state);
            uint64_t text_size = pattern_size * (is_large ? 2 : 3) + 4000 + random_next(&random_state) % 4000;
            uint8_t *text_bytes = arena_allocate_array<uint8_t>(arena, text_size);
            fill_text_around_pattern(text_bytes, text_size, {pattern_bytes, pattern_size}, &random_state);
            CutDocument cut_document;
            PieceShape shape = pattern_size % 2 == 0 ? PieceShape::Threshold : PIECE_SHAPES[random_next(&random_state) % 5];
            shaped_document_create(&cut_document, {text_bytes, text_size}, shape, 4095 + pattern_size, pattern_size % 3 == 0,
                                   arena, &random_state);
            ModelText model;
            model_text_create(&model, {text_bytes, text_size}, arena);
            check_some_ranges(&cut_document.document, &model, {pattern_bytes, pattern_size}, is_large ? 3 : 16,
                              &random_state);
            cut_document_destroy(&cut_document);
            arena_rewind(arena, arena_used_size);
        }
    }
}

// What one call of the snapshot search must write and where it must tell the caller to go on, for
// the pattern that model_find_matches was given.
static uint32_t model_search_matches(const ModelText *model, uint64_t pattern_size, uint64_t start_offset,
                                     uint64_t end_offset, uint64_t *match_offsets, uint32_t match_capacity,
                                     uint64_t *next_offset) {
    *next_offset = match_capacity == 0 || end_offset < start_offset ? start_offset : end_offset;
    uint32_t match_count = 0;
    uint64_t offset = start_offset;
    while (match_count < match_capacity && offset < end_offset && offset <= model->text.size) {
        uint64_t match_offset = model->match_at_or_behind[offset];
        if (match_offset == INVALID_OFFSET || match_offset >= end_offset) break;
        match_offsets[match_count++] = match_offset;
        offset = match_offset + pattern_size;
    }
    if (match_count > 0 && (match_count == match_capacity || offset > end_offset)) *next_offset = offset;
    return match_count;
}

static bool snapshot_position_is_consistent(const DocumentSnapshot *snapshot, DocumentSnapshotSearchPosition position) {
    if (position.piece_index > snapshot->piece_count) return false;
    uint64_t piece_offset = 0;
    for (uint64_t piece = 0; piece < position.piece_index; piece += 1) piece_offset += snapshot->pieces[piece].size;
    return piece_offset == position.piece_offset;
}

constexpr uint32_t CHECKED_MATCH_CAPACITY = 4096;
constexpr uint64_t UNWRITTEN_OFFSET = 0x5555555555555555ull;

// Calls the snapshot search over [start_offset, end_offset) until it has no more to report, with
// `match_capacity` per call, and compares every call with the model.
static void check_snapshot_range(const DocumentSnapshot *snapshot, const ModelText *model, String pattern,
                                 SearchOptions options, uint64_t start_offset, uint64_t end_offset, uint32_t match_capacity,
                                 DocumentSnapshotSearchPosition *position) {
    static uint64_t expected_offsets[CHECKED_MATCH_CAPACITY];
    static uint64_t actual_offsets[CHECKED_MATCH_CAPACITY + 1];
    uint64_t offset = start_offset;
    for (;;) {
        uint64_t expected_next_offset;
        uint64_t actual_next_offset = UNWRITTEN_OFFSET;
        uint32_t expected_count = model_search_matches(model, pattern.size, offset, end_offset, expected_offsets,
                                                       match_capacity, &expected_next_offset);
        actual_offsets[match_capacity] = UNWRITTEN_OFFSET;
        uint32_t actual_count = document_snapshot_search_matches(snapshot, pattern, options, offset, end_offset, position,
                                                                 actual_offsets, match_capacity, &actual_next_offset);
        bool is_equal = actual_count == expected_count && actual_next_offset == expected_next_offset &&
                        memcmp(actual_offsets, expected_offsets, expected_count * sizeof(uint64_t)) == 0;
        CHECK(is_equal);
        CHECK(actual_offsets[match_capacity] == UNWRITTEN_OFFSET);
        CHECK(snapshot_position_is_consistent(snapshot, *position));
        if (!is_equal) {
            reported_mismatch_count += 1;
            if (reported_mismatch_count <= 20) {
                fprintf(stderr,
                        "  snapshot: case %d, word %d, text size %llu, pieces %llu, pattern size %llu, range [%llu, %llu), "
                        "capacity %u: expected %u matches (first %lld) and next %llu, found %u (first %lld) and next %llu\n",
                        options.is_case_sensitive ? 1 : 0, options.is_whole_word ? 1 : 0, (unsigned long long)snapshot->size,
                        (unsigned long long)snapshot->piece_count, (unsigned long long)pattern.size,
                        (unsigned long long)offset, (unsigned long long)end_offset, match_capacity, expected_count,
                        (long long)(expected_count > 0 ? expected_offsets[0] : INVALID_OFFSET),
                        (unsigned long long)expected_next_offset, actual_count,
                        (long long)(actual_count > 0 ? actual_offsets[0] : INVALID_OFFSET),
                        (unsigned long long)actual_next_offset);
            }
        }
        if (match_capacity == 0 || expected_count < match_capacity || expected_next_offset >= end_offset) break;
        offset = expected_next_offset;
    }
}

// A caller that cuts the snapshot into ranges of `range_size` and goes on where each call tells it
// must get the matches of one call over the whole snapshot: none twice, none overlapping another.
static void check_snapshot_cut_ranges(const DocumentSnapshot *snapshot, const ModelText *model, String pattern,
                                      SearchOptions options, uint64_t range_size, uint32_t match_capacity,
                                      DocumentSnapshotSearchPosition *position) {
    static uint64_t expected_offsets[CHECKED_MATCH_CAPACITY];
    static uint64_t actual_offsets[CHECKED_MATCH_CAPACITY];
    uint64_t whole_next_offset;
    uint32_t expected_count = model_search_matches(model, pattern.size, 0, UINT64_MAX, expected_offsets,
                                                   CHECKED_MATCH_CAPACITY, &whole_next_offset);
    uint32_t actual_count = 0;
    uint64_t offset = 0;
    bool has_room = true;
    while (offset <= snapshot->size && has_room) {
        uint64_t next_offset = UNWRITTEN_OFFSET;
        uint32_t count = document_snapshot_search_matches(snapshot, pattern, options, offset, offset + range_size, position,
                                                          actual_offsets + actual_count, match_capacity, &next_offset);
        actual_count += count;
        CHECK(next_offset > offset);
        if (next_offset <= offset) break;
        offset = next_offset;
        has_room = actual_count + match_capacity <= CHECKED_MATCH_CAPACITY;
    }
    // Where the text has more matches than the arrays hold, the ones that were collected are compared.
    bool is_equal = (has_room ? actual_count == expected_count : actual_count <= expected_count) &&
                    memcmp(actual_offsets, expected_offsets, minimum(actual_count, expected_count) * sizeof(uint64_t)) == 0;
    CHECK(is_equal);
    if (!is_equal) {
        reported_mismatch_count += 1;
        if (reported_mismatch_count <= 20) {
            fprintf(stderr,
                    "  snapshot in ranges of %llu, capacity %u: case %d, word %d, text size %llu, pieces %llu, pattern size "
                    "%llu: expected %u matches, found %u\n",
                    (unsigned long long)range_size, match_capacity, options.is_case_sensitive ? 1 : 0,
                    options.is_whole_word ? 1 : 0, (unsigned long long)snapshot->size,
                    (unsigned long long)snapshot->piece_count, (unsigned long long)pattern.size, expected_count,
                    actual_count);
        }
    }
}

// Edits that leave no piece of the document as the snapshot saw it, and a part of them undone.
static void edit_document_further(Document *document, uint64_t *random_state) {
    static const uint8_t INSERTED[] = "aAb\xC3\xA9 #\x80";
    for (uint32_t round = 0; round < 6; round += 1) {
        uint64_t offset = random_next(random_state) % (document->size + 1);
        uint64_t removed_size = random_next(random_state) % (document->size - offset + 1);
        if (round < 5) removed_size = minimum<uint64_t>(removed_size, 3);
        DocumentEdit edit = {offset, removed_size, {INSERTED, random_next(random_state) % sizeof(INSERTED)}};
        ASSERT(document_apply_edits(document, &edit, 1, round));
    }
    uint64_t undo_group;
    document_undo(document, 1, &undo_group);
}

// Snapshots of small documents that are edited further: every range, with capacities of 0, 1, 2
// and many, the position carried from call to call in whatever direction the next range lies.
static void test_snapshot_every_range(Arena *arena) {
    uint64_t random_state = 99;
    uint8_t text_bytes[32];
    uint8_t pattern_bytes[32];
    uint64_t round_count = scaled(40);
    for (uint64_t round = 0; round < round_count; round += 1) {
        for (Alphabet alphabet : ALPHABETS) {
            uint64_t text_size = random_next(&random_state) % 25;
            fill_text(text_bytes, text_size, alphabet, &random_state);
            String text = {text_bytes, text_size};
            for (PieceShape shape : PIECE_SHAPES) {
                uint64_t arena_used_size = arena->used_size;
                CutDocument cut_document;
                shaped_document_create(&cut_document, text, shape, 0, round % 2 == 0, arena, &random_state);
                DocumentSnapshot snapshot;
                ASSERT(document_snapshot_create(&snapshot, &cut_document.document, arena));
                edit_document_further(&cut_document.document, &random_state);
                ModelText model;
                model_text_create(&model, text, arena);
                DocumentSnapshotSearchPosition position = {};
                for (uint32_t pattern_index = 0; pattern_index < 3; pattern_index += 1) {
                    String pattern =
                        random_pattern(text, alphabet, pattern_index == 0 ? 3 : 9, pattern_bytes, &random_state);
                    for (uint32_t variant = 0; variant < 4; variant += 1) {
                        SearchOptions options = {(variant & 1) != 0, (variant & 2) != 0};
                        model_find_matches(&model, pattern, options);
                        for (uint64_t range_size = 1; range_size <= text_size + 1; range_size += 1) {
                            check_snapshot_cut_ranges(&snapshot, &model, pattern, options, range_size,
                                                      1 + (uint32_t)(range_size + variant) % 3, &position);
                        }
                        for (uint64_t start_offset = 0; start_offset <= text_size + 1; start_offset += 1) {
                            for (uint64_t end_offset = 0; end_offset <= text_size + 2; end_offset += 1) {
                                uint32_t capacity = (uint32_t)(random_next(&random_state) % 4);
                                if (capacity == 3) capacity = CHECKED_MATCH_CAPACITY;
                                if (random_next(&random_state) % 16 == 0) position = {};
                                uint64_t checked_end_offset = end_offset == text_size + 2 ? UINT64_MAX : end_offset;
                                check_snapshot_range(&snapshot, &model, pattern, options, start_offset, checked_end_offset,
                                                     capacity, &position);
                            }
                        }
                    }
                }
                cut_document_destroy(&cut_document);
                arena_rewind(arena, arena_used_size);
            }
        }
    }
}

// Snapshots of texts that take several fills of the buffer, in every piece shape.
static void test_snapshot_random_texts(Arena *arena) {
    uint64_t random_state = 177;
    constexpr uint64_t TEXT_SIZE_LIMIT = 20000;
    uint8_t pattern_bytes[600];
    uint64_t round_count = scaled(40);
    for (uint64_t round = 0; round < round_count; round += 1) {
        for (Alphabet alphabet : ALPHABETS) {
            uint64_t arena_used_size = arena->used_size;
            uint64_t text_size = random_next(&random_state) % TEXT_SIZE_LIMIT;
            uint8_t *text_bytes = arena_allocate_array<uint8_t>(arena, text_size + 1);
            fill_text(text_bytes, text_size, alphabet, &random_state);
            String text = {text_bytes, text_size};
            uint64_t pattern_size_limit = 1 + random_next(&random_state) % (round % 3 == 0 ? 600 : 12);
            PieceShape shape = round % 2 == 0 ? PieceShape::Threshold : PIECE_SHAPES[random_next(&random_state) % 5];
            CutDocument cut_document;
            shaped_document_create(&cut_document, text, shape, 4095 + pattern_size_limit, round % 3 == 0, arena,
                                   &random_state);
            DocumentSnapshot snapshot;
            ASSERT(document_snapshot_create(&snapshot, &cut_document.document, arena));
            edit_document_further(&cut_document.document, &random_state);
            ModelText model;
            model_text_create(&model, text, arena);
            DocumentSnapshotSearchPosition position = {};
            for (uint32_t pattern_index = 0; pattern_index < 8; pattern_index += 1) {
                String pattern = random_pattern(text, alphabet, pattern_size_limit, pattern_bytes, &random_state);
                for (uint32_t variant = 0; variant < 4; variant += 1) {
                    SearchOptions options = {(variant & 1) != 0, (variant & 2) != 0};
                    model_find_matches(&model, pattern, options);
                    check_snapshot_range(&snapshot, &model, pattern, options, 0, UINT64_MAX, CHECKED_MATCH_CAPACITY,
                                         &position);
                    uint64_t range_size =
                        1 + random_next(&random_state) % (pattern_index % 2 == 0 ? 2 * pattern.size : 5000);
                    check_snapshot_cut_ranges(&snapshot, &model, pattern, options, range_size, CHECKED_MATCH_CAPACITY / 8,
                                              &position);
                    for (uint32_t range = 0; range < 6; range += 1) {
                        uint64_t first = random_next(&random_state) % (text_size + 2);
                        uint64_t second = random_next(&random_state) % (text_size + 2);
                        uint32_t capacity = range % 3 == 0   ? 1
                                            : range % 3 == 1 ? 2
                                                             : 1 + (uint32_t)(random_next(&random_state) % 300);
                        if (range == 5) position = {};
                        check_snapshot_range(&snapshot, &model, pattern, options, minimum(first, second),
                                             maximum(first, second), capacity, &position);
                    }
                }
            }
            cut_document_destroy(&cut_document);
            arena_rewind(arena, arena_used_size);
        }
    }
}

// Every match of the text, found one after the other in both directions and all at once through a
// snapshot, with all four sets of options.
static void check_all_matches(const Document *document, ModelText *model, String pattern, Arena *arena) {
    uint64_t arena_used_size = arena->used_size;
    DocumentSnapshot snapshot;
    ASSERT(document_snapshot_create(&snapshot, document, arena));
    for (uint32_t variant = 0; variant < 4; variant += 1) {
        SearchOptions options = {(variant & 1) != 0, (variant & 2) != 0};
        model_find_matches(model, pattern, options);
        uint64_t start_offset = 0;
        for (;;) {
            check_range(document, model, pattern, options, start_offset, UINT64_MAX);
            uint64_t match_offset = model_search_forward(model, start_offset, UINT64_MAX);
            if (match_offset == INVALID_OFFSET) break;
            start_offset = match_offset + 1;
        }
        uint64_t end_offset = UINT64_MAX;
        for (;;) {
            check_range(document, model, pattern, options, 0, end_offset);
            end_offset = model_search_backward(model, 0, end_offset);
            if (end_offset == INVALID_OFFSET) break;
        }
        DocumentSnapshotSearchPosition position = {};
        check_snapshot_range(&snapshot, model, pattern, options, 0, UINT64_MAX, 1 + variant * 7, &position);
    }
    arena_rewind(arena, arena_used_size);
}

// Ignoring case folds the 26 ASCII letters and nothing else: not their neighbours '@', '`', '['
// and '{', and no byte of 0x80 and above, where 0xC3 and 0xE3 differ in the case bit too.
static void test_case_folding(Arena *arena) {
    uint64_t random_state = 5;
    // Every byte value, each followed by '.', which makes every byte from 0x80 an invalid byte of its own.
    uint8_t text_bytes[512];
    for (uint64_t byte = 0; byte < 256; byte += 1) {
        text_bytes[2 * byte] = (uint8_t)byte;
        text_bytes[2 * byte + 1] = '.';
    }
    String text = {text_bytes, sizeof(text_bytes)};
    constexpr PieceShape BYTE_SHAPES[] = {PieceShape::One, PieceShape::SingleBytes};
    for (PieceShape shape : BYTE_SHAPES) {
        uint64_t arena_used_size = arena->used_size;
        CutDocument cut_document;
        shaped_document_create(&cut_document, text, shape, 0, true, arena, &random_state);
        ModelText model;
        model_text_create(&model, text, arena);
        for (uint64_t byte = 0; byte < 256; byte += 1) {
            if (byte == '.') continue;
            uint8_t pattern_byte = (uint8_t)byte;
            String pattern = {&pattern_byte, 1};
            bool is_letter = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
            uint64_t other_case = is_letter ? byte ^ 0x20 : byte;
            const Document *document = &cut_document.document;
            CHECK(document_search_forward(document, pattern, {true, false}, 0, UINT64_MAX) == 2 * byte);
            CHECK(document_search_backward(document, pattern, {true, false}, 0, UINT64_MAX) == 2 * byte);
            CHECK(document_search_forward(document, pattern, {false, false}, 0, UINT64_MAX) ==
                  2 * minimum(byte, other_case));
            CHECK(document_search_backward(document, pattern, {false, false}, 0, UINT64_MAX) ==
                  2 * maximum(byte, other_case));
            check_all_matches(document, &model, pattern, arena);
            // With the '.' in front or behind, the letter is not the rare byte of the pattern.
            uint8_t pair_bytes[2] = {'.', pattern_byte};
            check_all_matches(document, &model, {pair_bytes, 2}, arena);
            pair_bytes[0] = pattern_byte;
            pair_bytes[1] = '.';
            check_all_matches(document, &model, {pair_bytes, 2}, arena);
        }
        cut_document_destroy(&cut_document);
        arena_rewind(arena, arena_used_size);
    }

    // Patterns in mixed case whose rare byte is a letter, in texts of both cases and of the neighbours.
    static const char *const WORDS[] = {"qZ", "Qz", "QZ", "qz", "q@", "Q`",  "z[", "Z{",
                                        "@q", "`Q", "[z", "{Z", "zQ", "ZQj", "jqz"};
    uint8_t words_text[256];
    uint64_t words_text_size = 0;
    for (uint32_t round = 0; round < 60; round += 1) {
        String word = string_from_c_string(WORDS[random_next(&random_state) % (sizeof(WORDS) / sizeof(WORDS[0]))]);
        memcpy(words_text + words_text_size, word.data, word.size);
        words_text_size += word.size;
        if (round % 3 == 0) words_text[words_text_size++] = ' ';
    }
    constexpr PieceShape WORD_SHAPES[] = {PieceShape::One, PieceShape::Small};
    for (PieceShape shape : WORD_SHAPES) {
        uint64_t arena_used_size = arena->used_size;
        CutDocument cut_document;
        shaped_document_create(&cut_document, {words_text, words_text_size}, shape, 0, false, arena, &random_state);
        ModelText model;
        model_text_create(&model, {words_text, words_text_size}, arena);
        for (const char *word : WORDS) check_all_matches(&cut_document.document, &model, string_from_c_string(word), arena);
        cut_document_destroy(&cut_document);
        arena_rewind(arena, arena_used_size);
    }
}

// A word between two units, for every pair of valid code points of each size and class and of
// invalid sequences: what the UTF-8 rule and the whole word rule see on either side of a match, at
// the ends of the document too, in one piece and with a piece boundary at every offset.
static void test_match_neighbours(Arena *arena) {
    uint64_t random_state = 6;
    constexpr uint64_t VALID_COUNT = sizeof(VALID_UNITS) / sizeof(VALID_UNITS[0]);
    constexpr uint64_t INVALID_COUNT = sizeof(INVALID_UNITS) / sizeof(INVALID_UNITS[0]);
    static const char *const PATTERNS[] = {"ab", "a", "\xC3\xA9", "\xA9", "\x80", "\xF0\x9F", "b\xF0", "\x98\x80"};
    uint64_t unit_count = VALID_COUNT + INVALID_COUNT + 1;
    uint64_t pair_step = memory_is_guarded() ? 7 : IS_OPTIMIZED_BUILD ? 1 : 3;
    for (uint64_t pair = 0; pair < unit_count * unit_count; pair += pair_step) {
        uint64_t before_index = pair / unit_count;
        uint64_t after_index = pair % unit_count;
        // The last index stands for no unit: the word is at that end of the document.
        String before = before_index < VALID_COUNT      ? string_from_c_string(VALID_UNITS[before_index])
                        : before_index < unit_count - 1 ? string_from_c_string(INVALID_UNITS[before_index - VALID_COUNT])
                                                        : String{};
        String after = after_index < VALID_COUNT      ? string_from_c_string(VALID_UNITS[after_index])
                       : after_index < unit_count - 1 ? string_from_c_string(INVALID_UNITS[after_index - VALID_COUNT])
                                                      : String{};
        String pattern = string_from_c_string(PATTERNS[pair % (sizeof(PATTERNS) / sizeof(PATTERNS[0]))]);
        uint8_t text_bytes[32];
        uint64_t text_size = 0;
        memcpy(text_bytes, before.data, before.size);
        text_size += before.size;
        memcpy(text_bytes + text_size, pattern.data, pattern.size);
        text_size += pattern.size;
        memcpy(text_bytes + text_size, after.data, after.size);
        text_size += after.size;
        constexpr PieceShape SHAPES[] = {PieceShape::One, PieceShape::SingleAdded};
        for (PieceShape shape : SHAPES) {
            uint64_t arena_used_size = arena->used_size;
            CutDocument cut_document;
            shaped_document_create(&cut_document, {text_bytes, text_size}, shape, 0, pair % 2 == 0, arena, &random_state);
            ModelText model;
            model_text_create(&model, {text_bytes, text_size}, arena);
            check_all_matches(&cut_document.document, &model, pattern, arena);
            cut_document_destroy(&cut_document);
            arena_rewind(arena, arena_used_size);
        }
    }
}

// A match at every offset around the places where the buffer ends after its first fills, with a code
// point of four bytes in front of it and behind it, of class Word or not: the bytes that decide
// the match conditions lie on both sides of an edge of the buffer.
static void test_buffer_edges(Arena *arena) {
    uint64_t random_state = 8;
    constexpr uint64_t TEXT_SIZE = 1700;
    static const char *const NEIGHBOURS[] = {"\xF0\x90\x90\x80", "\xF0\x9F\x98\x80", "\xF0\x9F\x98", "\x80\x80\x80\x80"};
    static const char *const PATTERNS[] = {"a", "aB", "\x98\x80", "\x80\xC3\xA9"};
    uint8_t text_bytes[TEXT_SIZE];
    uint64_t offset_step = memory_is_guarded() ? 5 : 1;
    for (uint64_t pattern_index = 0; pattern_index < 4; pattern_index += 1) {
        String pattern = string_from_c_string(PATTERNS[pattern_index]);
        for (uint64_t planted_offset = 490; planted_offset < 560; planted_offset += offset_step) {
            String neighbour = string_from_c_string(NEIGHBOURS[(planted_offset + pattern_index) % 4]);
            memset(text_bytes, '.', TEXT_SIZE);
            // Once near the front and once near the back, which is where a backward search has its first edges.
            uint64_t places[] = {planted_offset, TEXT_SIZE - planted_offset - pattern.size};
            for (uint64_t place : places) {
                memcpy(text_bytes + place - neighbour.size, neighbour.data, neighbour.size);
                memcpy(text_bytes + place, pattern.data, pattern.size);
                memcpy(text_bytes + place + pattern.size, neighbour.data, neighbour.size);
            }
            uint64_t arena_used_size = arena->used_size;
            CutDocument cut_document;
            PieceShape shape = planted_offset % 2 == 0 ? PieceShape::One : PieceShape::Small;
            shaped_document_create(&cut_document, {text_bytes, TEXT_SIZE}, shape, 0, true, arena, &random_state);
            ModelText model;
            model_text_create(&model, {text_bytes, TEXT_SIZE}, arena);
            check_all_matches(&cut_document.document, &model, pattern, arena);
            cut_document_destroy(&cut_document);
            arena_rewind(arena, arena_used_size);
        }
    }
}

// A worker thread searches a snapshot, as a job will, while the test thread goes on editing the
// document. The worker counts what differs from the matches the test thread computed before.
struct SnapshotSearcher {
    const DocumentSnapshot *snapshot;
    String pattern;
    const uint64_t *expected_offsets[4];   // per set of options
    uint64_t expected_counts[4];
    uint64_t round_count;
    uint64_t difference_count;
    std::atomic<bool> is_finished;
};

static void *snapshot_searcher_run(void *parameter) {
    SnapshotSearcher *searcher = (SnapshotSearcher *)parameter;
    uint64_t match_offsets[61];
    for (uint64_t round = 0; round < searcher->round_count; round += 1) {
        uint32_t variant = (uint32_t)(round % 4);
        SearchOptions options = {(variant & 1) != 0, (variant & 2) != 0};
        uint32_t match_capacity = 1 + (uint32_t)(round * 7 % 61);
        DocumentSnapshotSearchPosition position = {};
        uint64_t offset = 0;
        uint64_t found_count = 0;
        while (offset < searcher->snapshot->size) {
            uint32_t match_count =
                document_snapshot_search_matches(searcher->snapshot, searcher->pattern, options, offset, UINT64_MAX,
                                                 &position, match_offsets, match_capacity, &offset);
            for (uint32_t match = 0; match < match_count; match += 1) {
                bool is_expected = found_count < searcher->expected_counts[variant] &&
                                   searcher->expected_offsets[variant][found_count] == match_offsets[match];
                if (!is_expected) searcher->difference_count += 1;
                found_count += 1;
            }
        }
        if (found_count != searcher->expected_counts[variant]) searcher->difference_count += 1;
    }
    searcher->is_finished.store(true);
    return nullptr;
}

static void test_snapshot_on_worker_thread(Arena *arena) {
    uint64_t random_state = 31337;
    uint64_t arena_used_size = arena->used_size;
    uint64_t text_size = 300000;
    uint8_t *text_bytes = arena_allocate_array<uint8_t>(arena, text_size);
    fill_text(text_bytes, text_size, Alphabet::Mixed, &random_state);
    String text = {text_bytes, text_size};
    CutDocument cut_document;
    shaped_document_create(&cut_document, text, PieceShape::Threshold, 4100, true, arena, &random_state);
    DocumentSnapshot snapshot;
    ASSERT(document_snapshot_create(&snapshot, &cut_document.document, arena));
    ModelText model;
    model_text_create(&model, text, arena);

    SnapshotSearcher searcher = {};
    searcher.snapshot = &snapshot;
    searcher.pattern = string_literal("a");
    searcher.round_count = scaled(48);
    for (uint32_t variant = 0; variant < 4; variant += 1) {
        model_find_matches(&model, searcher.pattern, {(variant & 1) != 0, (variant & 2) != 0});
        uint64_t *expected_offsets = arena_allocate_array<uint64_t>(arena, text_size);
        uint64_t expected_count = 0;
        for (uint64_t offset = model.match_at_or_behind[0]; offset != INVALID_OFFSET;
             offset = model.match_at_or_behind[minimum(offset + searcher.pattern.size, text_size + 1)]) {
            expected_offsets[expected_count++] = offset;
        }
        CHECK(expected_count > 100);
        searcher.expected_offsets[variant] = expected_offsets;
        searcher.expected_counts[variant] = expected_count;
    }

    pthread_t thread;
    ASSERT(pthread_create(&thread, nullptr, snapshot_searcher_run, &searcher) == 0);
    uint64_t edit_count = 0;
    while (!searcher.is_finished.load()) {
        // Insertions fill the added store behind the bytes the snapshot reads, removals and undo
        // rebuild the piece tree that the snapshot has a copy of.
        if (edit_count < 100000) {
            uint64_t offset = random_next(&random_state) % (cut_document.document.size + 1);
            uint64_t removed_size = minimum<uint64_t>(cut_document.document.size - offset, random_next(&random_state) % 40);
            DocumentEdit edit = {offset, removed_size, {text_bytes + edit_count % 1000, random_next(&random_state) % 64}};
            ASSERT(document_apply_edits(&cut_document.document, &edit, 1, edit_count / 3));
            uint64_t undo_group;
            if (edit_count % 16 == 15) document_undo(&cut_document.document, 8, &undo_group);
            edit_count += 1;
        } else {
            sched_yield();
        }
    }
    ASSERT(pthread_join(thread, nullptr) == 0);
    CHECK(searcher.difference_count == 0);
    CHECK(edit_count > 0);
    cut_document_destroy(&cut_document);
    arena_rewind(arena, arena_used_size);
}

constexpr uint64_t POSITION_COST_TIME_LIMIT = 100000000;

// A sequence of calls with one position costs the pieces that the position passes, not the pieces in
// front of the range: calls of one byte each walk up and down the end of a snapshot of 200000 pieces.
static void test_snapshot_position_cost(Arena *arena) {
    constexpr uint64_t TEXT_SIZE = 200000;
    constexpr uint64_t CALL_COUNT = 4000;
    uint64_t arena_used_size = arena->used_size;
    uint64_t random_state = 14;
    uint8_t *text_bytes = arena_allocate_array<uint8_t>(arena, TEXT_SIZE);
    fill_text(text_bytes, TEXT_SIZE, Alphabet::TwoLetters, &random_state);
    Document document;
    ASSERT(document_create(&document, {text_bytes, TEXT_SIZE}, 0, nullptr));
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(arena, DOCUMENT_EDITS_PER_CALL_LIMIT);
    for (uint64_t offset = 0; offset < TEXT_SIZE;) {
        uint64_t edit_count = 0;
        for (; offset < TEXT_SIZE && edit_count < DOCUMENT_EDITS_PER_CALL_LIMIT; offset += 2) {
            edits[edit_count++] = {offset, 1, {text_bytes + offset, 1}};
        }
        ASSERT(document_apply_edits(&document, edits, edit_count, 1));
    }
    ASSERT(document.piece_count == TEXT_SIZE);
    DocumentSnapshot snapshot;
    ASSERT(document_snapshot_create(&snapshot, &document, arena));

    DocumentSnapshotSearchPosition position = {};
    uint64_t difference_count = 0;
    uint64_t fastest_elapsed = UINT64_MAX;
    uint64_t fastest_thread_elapsed = UINT64_MAX;
    for (uint32_t pass = 0; pass < 3; pass += 1) {
        TestTimes start_times = test_times_now();
        for (uint64_t call = 0; call < 2 * CALL_COUNT; call += 1) {
            uint64_t distance_from_end = call < CALL_COUNT ? CALL_COUNT - call : call - CALL_COUNT + 1;
            uint64_t start_offset = TEXT_SIZE - distance_from_end;
            uint64_t match_offset = INVALID_OFFSET;
            uint64_t next_offset;
            uint32_t match_count =
                document_snapshot_search_matches(&snapshot, string_literal("a"), {true, false}, start_offset,
                                                 start_offset + 1, &position, &match_offset, 1, &next_offset);
            bool is_match = text_bytes[start_offset] == 'a';
            if (match_count != (is_match ? 1u : 0u) || (is_match && match_offset != start_offset)) difference_count += 1;
            if (position.piece_index + 2 * CALL_COUNT < TEXT_SIZE) difference_count += 1;
        }
        TestTimes times = test_times_since(start_times);
        fastest_elapsed = minimum(fastest_elapsed, times.clock_nanoseconds);
        fastest_thread_elapsed = minimum(fastest_thread_elapsed, times.thread_nanoseconds);
        if (fastest_thread_elapsed < POSITION_COST_TIME_LIMIT) break;
    }
    CHECK(difference_count == 0);
    // Calls that walked from the start of the piece list each time would take a second and more of
    // processor time, which is what is judged; the fastest of three passes counts.
    if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) {
        CHECK(fastest_thread_elapsed < POSITION_COST_TIME_LIMIT);
        printf("snapshot, a call for one byte behind %llu pieces with a carried position: %.0f ns\n",
               (unsigned long long)(TEXT_SIZE - 2 * CALL_COUNT), (double)fastest_elapsed / (double)(2 * CALL_COUNT));
    }
    document_destroy(&document);
    arena_rewind(arena, arena_used_size);
}

constexpr int32_t CHILD_EXIT_RETURNED = 70;         // with the matches that a zero-filled position gets
constexpr int32_t CHILD_EXIT_RETURNED_OTHER = 71;   // with other matches
constexpr int32_t CHILD_EXIT_ASSERTED = 72;
constexpr int32_t CHILD_EXIT_FAULTED = 73;

static void child_exit_on_signal(int signal_number) {
    _exit(signal_number == SIGABRT ? CHILD_EXIT_ASSERTED : CHILD_EXIT_FAULTED);
}

// What one call for the matches from `start_offset` on does with `position`, tried in a child
// process because an ASSERT ends the process. Returns one of the exit codes above, or -1.
static int32_t snapshot_search_outcome(const DocumentSnapshot *snapshot, String pattern, uint64_t start_offset,
                                       DocumentSnapshotSearchPosition position) {
    constexpr uint32_t CAPACITY = 64;
    uint64_t expected_offsets[CAPACITY];
    uint64_t actual_offsets[CAPACITY];
    uint64_t next_offset;
    DocumentSnapshotSearchPosition start_position = {};
    uint32_t expected_count = document_snapshot_search_matches(snapshot, pattern, {true, false}, start_offset, UINT64_MAX,
                                                               &start_position, expected_offsets, CAPACITY, &next_offset);
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    ASSERT(child >= 0);
    if (child == 0) {
        signal(SIGABRT, child_exit_on_signal);
        signal(SIGSEGV, child_exit_on_signal);
        signal(SIGBUS, child_exit_on_signal);
        // The message of an expected ASSERT would read like a failure of the test.
        if (freopen("/dev/null", "w", stderr) == nullptr) _exit(1);
        uint32_t actual_count = document_snapshot_search_matches(snapshot, pattern, {true, false}, start_offset, UINT64_MAX,
                                                                 &position, actual_offsets, CAPACITY, &next_offset);
        bool is_equal = actual_count == expected_count &&
                        memcmp(actual_offsets, expected_offsets, expected_count * sizeof(uint64_t)) == 0;
        _exit(is_equal ? CHILD_EXIT_RETURNED : CHILD_EXIT_RETURNED_OTHER);
    }
    int32_t status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// A position that has left the start and is given a snapshot with other pieces stops the process;
// one that stands at the start is good for every snapshot.
static void test_snapshot_position_of_other_snapshot(Arena *arena) {
    constexpr uint64_t TEXT_SIZE = 4000;
    constexpr uint64_t EDIT_COUNT = 500;
    uint64_t arena_used_size = arena->used_size;
    uint64_t random_state = 31;
    uint8_t *text_bytes = arena_allocate_array<uint8_t>(arena, TEXT_SIZE);
    fill_text(text_bytes, TEXT_SIZE, Alphabet::TwoLetters, &random_state);
    String text = {text_bytes, TEXT_SIZE};
    String pattern = {text_bytes + TEXT_SIZE - 12, 8};
    DocumentEdit *edits = arena_allocate_array<DocumentEdit>(arena, EDIT_COUNT);

    // Two documents of the same text, the same size, the same change_sequence and the same number
    // of pieces, which are 1 byte long in one and 3 bytes in the other.
    Document documents[2];
    DocumentSnapshot snapshots[2];
    for (uint64_t index = 0; index < 2; index += 1) {
        uint64_t piece_size = index == 0 ? 1 : 3;
        ASSERT(document_create(&documents[index], text, 0, nullptr));
        for (uint64_t edit = 0; edit < EDIT_COUNT; edit += 1) {
            uint64_t offset = edit * 2 * piece_size;
            edits[edit] = {offset, piece_size, {text_bytes + offset, piece_size}};
        }
        ASSERT(document_apply_edits(&documents[index], edits, EDIT_COUNT, 1));
        ASSERT(document_snapshot_create(&snapshots[index], &documents[index], arena));
    }
    CHECK(snapshots[0].change_sequence == snapshots[1].change_sequence && snapshots[0].size == snapshots[1].size);
    CHECK(snapshots[0].piece_count == snapshots[1].piece_count);

    uint64_t match_offset;
    uint64_t next_offset;
    DocumentSnapshotSearchPosition far_position = {};
    document_snapshot_search_matches(&snapshots[0], pattern, {true, false}, 900, 1000, &far_position, &match_offset, 1,
                                     &next_offset);
    CHECK(far_position.piece_index > 0);
    DocumentSnapshotSearchPosition returned_position = far_position;
    document_snapshot_search_matches(&snapshots[0], string_literal("#"), {true, false}, 0, 1, &returned_position,
                                     &match_offset, 1, &next_offset);
    CHECK(returned_position.piece_index == 0 && returned_position.piece_offset == 0);

    DocumentSnapshot copied_snapshot = snapshots[0];
    DocumentSnapshot second_snapshot;
    ASSERT(document_snapshot_create(&second_snapshot, &documents[0], arena));
    CHECK(snapshot_search_outcome(&snapshots[0], pattern, 0, far_position) == CHILD_EXIT_RETURNED);
    CHECK(snapshot_search_outcome(&copied_snapshot, pattern, 0, far_position) == CHILD_EXIT_RETURNED);
    CHECK(snapshot_search_outcome(&second_snapshot, pattern, 0, far_position) == CHILD_EXIT_RETURNED);
    CHECK(snapshot_search_outcome(&snapshots[1], pattern, 0, {}) == CHILD_EXIT_RETURNED);
    CHECK(snapshot_search_outcome(&snapshots[1], pattern, 0, returned_position) == CHILD_EXIT_RETURNED);

    // The snapshot of another document, searched in front of and behind where the position stands.
    CHECK(snapshot_search_outcome(&snapshots[1], pattern, 0, far_position) == CHILD_EXIT_ASSERTED);
    CHECK(snapshot_search_outcome(&snapshots[1], pattern, 2000, far_position) == CHILD_EXIT_ASSERTED);
    // A position that stands at the start again belongs to the snapshot of its next call.
    document_snapshot_search_matches(&snapshots[1], pattern, {true, false}, 900, 1000, &returned_position, &match_offset, 1,
                                     &next_offset);
    CHECK(returned_position.piece_index > 0);
    CHECK(snapshot_search_outcome(&snapshots[1], pattern, 0, returned_position) == CHILD_EXIT_RETURNED);
    CHECK(snapshot_search_outcome(&snapshots[0], pattern, 0, returned_position) == CHILD_EXIT_ASSERTED);

    // A later snapshot of the same document: one byte in front of the position is gone.
    DocumentEdit removal = {10, 1, {}};
    ASSERT(document_apply_edits(&documents[0], &removal, 1, 2));
    DocumentSnapshot later_snapshot;
    ASSERT(document_snapshot_create(&later_snapshot, &documents[0], arena));
    CHECK(snapshot_search_outcome(&later_snapshot, pattern, 0, {}) == CHILD_EXIT_RETURNED);
    CHECK(snapshot_search_outcome(&later_snapshot, pattern, 0, far_position) == CHILD_EXIT_ASSERTED);
    CHECK(snapshot_search_outcome(&later_snapshot, pattern, 2000, far_position) == CHILD_EXIT_ASSERTED);
    // The snapshot from before the edit is still what it was.
    CHECK(snapshot_search_outcome(&snapshots[0], pattern, 2000, far_position) == CHILD_EXIT_RETURNED);

    // A call that searches nothing does not look at the position.
    DocumentSnapshotSearchPosition unused_position = far_position;
    CHECK(document_snapshot_search_matches(&later_snapshot, pattern, {true, false}, 0, UINT64_MAX, &unused_position,
                                           &match_offset, 0, &next_offset) == 0);
    CHECK(document_snapshot_search_matches(&later_snapshot, pattern, {true, false}, 50, 50, &unused_position, &match_offset,
                                           1, &next_offset) == 0);
    CHECK(memcmp(&unused_position, &far_position, sizeof(far_position)) == 0);

    document_destroy(&documents[0]);
    document_destroy(&documents[1]);
    arena_rewind(arena, arena_used_size);
}

// The stack that the searches use, measured: they run on a thread whose stack was filled with a
// marker, and the lowest address that lost the marker tells how deep they went.
struct StackProbe {
    const Document *document;
    const DocumentSnapshot *snapshot;
    String patterns[2];
    const uint8_t *entry_frame;
};

static void *stack_probe_run(void *parameter) {
    StackProbe *probe = (StackProbe *)parameter;
    probe->entry_frame = (const uint8_t *)__builtin_frame_address(0);
    for (String pattern : probe->patterns) {
        for (uint32_t variant = 0; variant < 4; variant += 1) {
            SearchOptions options = {(variant & 1) != 0, (variant & 2) != 0};
            document_search_forward(probe->document, pattern, options, 0, UINT64_MAX);
            document_search_backward(probe->document, pattern, options, 0, UINT64_MAX);
            DocumentSnapshotSearchPosition position = {};
            uint64_t match_offset;
            uint64_t next_offset;
            document_snapshot_search_matches(probe->snapshot, pattern, options, 0, UINT64_MAX, &position, &match_offset, 1,
                                             &next_offset);
        }
    }
    return nullptr;
}

static void test_stack_use(Arena *arena) {
    constexpr uint64_t STACK_SIZE = 512 * 1024;
    constexpr uint8_t MARKER = 0xA5;
    uint64_t random_state = 12;
    uint64_t arena_used_size = arena->used_size;
    uint64_t text_size = 200000;
    uint8_t *text_bytes = arena_allocate_array<uint8_t>(arena, text_size);
    fill_text(text_bytes, text_size, Alphabet::Mixed, &random_state);
    CutDocument cut_document;
    shaped_document_create(&cut_document, {text_bytes, text_size}, PieceShape::Random, 0, true, arena, &random_state);
    DocumentSnapshot snapshot;
    ASSERT(document_snapshot_create(&snapshot, &cut_document.document, arena));
    uint8_t *pattern_bytes = arena_allocate_array<uint8_t>(arena, SEARCH_PATTERN_SIZE_LIMIT);
    memcpy(pattern_bytes, text_bytes + text_size / 2, SEARCH_PATTERN_SIZE_LIMIT);
    pattern_bytes[SEARCH_PATTERN_SIZE_LIMIT - 1] ^= 1;
    StackProbe probe = {
        &cut_document.document, &snapshot, {{pattern_bytes, 1}, {pattern_bytes, SEARCH_PATTERN_SIZE_LIMIT}}, nullptr};

    uint8_t *stack = (uint8_t *)mmap(nullptr, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ASSERT(stack != MAP_FAILED);
    memset(stack, MARKER, STACK_SIZE);
    pthread_attr_t attributes;
    ASSERT(pthread_attr_init(&attributes) == 0);
    size_t default_stack_size = 0;
    ASSERT(pthread_attr_getstacksize(&attributes, &default_stack_size) == 0);
    ASSERT(pthread_attr_setstack(&attributes, stack, STACK_SIZE) == 0);
    pthread_t thread;
    ASSERT(pthread_create(&thread, &attributes, stack_probe_run, &probe) == 0);
    ASSERT(pthread_join(thread, nullptr) == 0);
    pthread_attr_destroy(&attributes);
    uint64_t untouched_size = 0;
    while (untouched_size < STACK_SIZE && stack[untouched_size] == MARKER) untouched_size += 1;
    uint64_t used_size = (uint64_t)(probe.entry_frame - (stack + untouched_size));
    // text/search.h states about 81 KB, and 86 KB for a debug build.
    CHECK(used_size > 80 * 1024 && used_size < 90 * 1024);
    printf("stack of one search call: %llu bytes; a thread started with default attributes has %llu KB\n",
           (unsigned long long)used_size, (unsigned long long)(default_stack_size / 1024));
    munmap(stack, STACK_SIZE);
    cut_document_destroy(&cut_document);
    arena_rewind(arena, arena_used_size);
}

// All matches of a snapshot, collected `match_capacity` at a time. Returns their count.
static uint64_t count_snapshot_matches(const DocumentSnapshot *snapshot, String pattern, SearchOptions options,
                                       uint64_t *match_offsets, uint32_t match_capacity) {
    DocumentSnapshotSearchPosition position = {};
    uint64_t match_count = 0;
    uint64_t offset = 0;
    while (offset < snapshot->size) {
        match_count += document_snapshot_search_matches(snapshot, pattern, options, offset, UINT64_MAX, &position,
                                                        match_offsets, match_capacity, &offset);
    }
    return match_count;
}

// The numbers that text/search.h quotes for the snapshot search, from 64 MB of text like source
// code and from a text with a match in every second byte.
static void test_snapshot_speed(Arena *arena) {
    static const char *const WORDS[] = {"static", "const",  "uint64_t", "return",  "if",      "else",    "while",
                                        "for",    "struct", "bool",     "void",    "offset",  "size",    "piece",
                                        "buffer", "index",  "count",    "line",    "start",   "end",     "text",
                                        "bytes",  "search", "forward",  "minimum", "nullptr", "document"};
    static const char *const MARKS[] = {" ",  " ",   " ",   "_",   "->",   ".",    "(",  ")",
                                        ", ", ";\n", " = ", " + ", " == ", " {\n", "}\n"};
    constexpr uint32_t MATCH_CAPACITY = 1 << 16;
    uint64_t arena_used_size = arena->used_size;
    uint64_t size = IS_OPTIMIZED_BUILD && !memory_is_guarded() ? 64ull << 20 : 1ull << 20;
    uint8_t *text = arena_allocate_array<uint8_t>(arena, size);
    uint64_t *match_offsets = arena_allocate_array<uint64_t>(arena, MATCH_CAPACITY);
    uint64_t random_state = 17;
    uint64_t letter_count = 0;
    for (uint64_t offset = 0; offset < size;) {
        uint64_t random = random_next(&random_state);
        String word = string_from_c_string(WORDS[random % (sizeof(WORDS) / sizeof(WORDS[0]))]);
        String mark = string_from_c_string(MARKS[(random >> 32) % (sizeof(MARKS) / sizeof(MARKS[0]))]);
        for (uint64_t index = 0; index < word.size + mark.size && offset < size; index += 1) {
            text[offset] = index < word.size ? word.data[index] : mark.data[index - word.size];
            letter_count += text[offset] == 'e' ? 1 : 0;
            offset += 1;
        }
    }
    Document document;
    ASSERT(document_create(&document, {text, size}, 0, nullptr));
    DocumentSnapshot snapshot;
    ASSERT(document_snapshot_create(&snapshot, &document, arena));
    String absent = string_literal("document_search_backward");
    SearchOptions exact = {true, false};
    uint64_t start_time = time_now_nanoseconds();
    CHECK(document_search_forward(&document, absent, exact, 0, UINT64_MAX) == INVALID_OFFSET);
    double document_seconds = (double)(time_now_nanoseconds() - start_time) / 1e9;
    start_time = time_now_nanoseconds();
    CHECK(count_snapshot_matches(&snapshot, absent, exact, match_offsets, MATCH_CAPACITY) == 0);
    double snapshot_seconds = (double)(time_now_nanoseconds() - start_time) / 1e9;
    start_time = time_now_nanoseconds();
    CHECK(count_snapshot_matches(&snapshot, string_literal("e"), exact, match_offsets, MATCH_CAPACITY) == letter_count);
    double letter_nanoseconds = (double)(time_now_nanoseconds() - start_time) / (double)letter_count;
    document_destroy(&document);

    for (uint64_t offset = 0; offset < size; offset += 1) text[offset] = offset % 2 == 0 ? 'e' : ' ';
    ASSERT(document_create(&document, {text, size}, 0, nullptr));
    ASSERT(document_snapshot_create(&snapshot, &document, arena));
    start_time = time_now_nanoseconds();
    CHECK(count_snapshot_matches(&snapshot, string_literal("e"), exact, match_offsets, MATCH_CAPACITY) == size / 2);
    double dense_nanoseconds = (double)(time_now_nanoseconds() - start_time) / (double)(size / 2);
    document_destroy(&document);
    if (IS_OPTIMIZED_BUILD && !memory_is_guarded()) {
        double gigabytes = (double)size / (double)(1ull << 30);
        printf("snapshot, ordinary text without a match: %.1f GB/s (document_search_forward: %.1f GB/s)\n",
               gigabytes / snapshot_seconds, gigabytes / document_seconds);
        printf("snapshot, a match in every second byte: %.1f ns per match\n", dense_nanoseconds);
        printf("snapshot, every \"e\" of ordinary text (one byte in %.0f): %.1f ns per match\n",
               (double)size / (double)letter_count, letter_nanoseconds);
    }
    arena_rewind(arena, arena_used_size);
}

int32_t main() {
    Arena arena = arena_create(1ull << 30);
    test_every_range_of_small_texts(&arena);
    test_random_texts(&arena);
    test_delicate_patterns(&arena);
    test_case_folding(&arena);
    test_match_neighbours(&arena);
    test_buffer_edges(&arena);
    test_snapshot_every_range(&arena);
    test_snapshot_random_texts(&arena);
    test_snapshot_on_worker_thread(&arena);
    test_snapshot_position_cost(&arena);
    test_snapshot_position_of_other_snapshot(&arena);
    test_stack_use(&arena);
    test_snapshot_speed(&arena);
    arena_destroy(&arena);
    return test_finish("text_search_model");
}
