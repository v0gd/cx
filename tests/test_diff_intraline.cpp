#include <cstdio>

#include "base/memory.h"
#include "base/string.h"
#include "diff/diff.h"
#include "diff/diff_intraline_tokens.h"
#include "test.h"

constexpr uint64_t TEST_ARENA_SIZE = 16ull << 20;

static bool model_is_letter(uint8_t byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
}

static bool model_is_digit(uint8_t byte) {
    return byte >= '0' && byte <= '9';
}

static bool model_is_whitespace(uint8_t byte) {
    return byte == ' ' || byte == '\t';
}

static bool model_is_continuation(uint8_t byte) {
    return byte >= 0x80 && byte <= 0xBF;
}

// The model decides for every offset on its own what the byte there belongs to and whether a token
// starts there, by looking backwards, where the tokenizer scans forwards from a known token start.
static bool model_is_in_long_sequence(String line, uint64_t offset) {
    while (offset > 0 && model_is_continuation(line.data[offset])) offset -= 1;
    return line.data[offset] >= 0xE0;
}

static bool model_is_in_word(String line, uint64_t offset) {
    uint8_t byte = line.data[offset];
    if (model_is_letter(byte) || (byte >= 0xC0 && byte <= 0xDF)) return true;
    if (model_is_continuation(byte)) return !model_is_in_long_sequence(line, offset);
    if (!model_is_digit(byte)) return false;
    // Digits belong to a word exactly when a byte of a word precedes them.
    while (offset > 0 && model_is_digit(line.data[offset - 1])) offset -= 1;
    return offset > 0 && model_is_in_word(line, offset - 1);
}

static bool model_is_token_start(String line, uint64_t offset) {
    if (offset == 0) return true;
    uint8_t byte = line.data[offset];
    uint8_t previous = line.data[offset - 1];
    if (model_is_whitespace(byte)) return !model_is_whitespace(previous);
    if (model_is_digit(byte)) return !model_is_digit(previous) && !model_is_in_word(line, offset - 1);
    if (model_is_in_word(line, offset)) {
        if (byte >= 'A' && byte <= 'Z' && previous >= 'a' && previous <= 'z') return true;
        return !model_is_in_word(line, offset - 1);
    }
    return !model_is_continuation(byte);
}

static DiffIntralineTokenKind model_token_kind(uint8_t first_byte) {
    if (model_is_letter(first_byte) || (first_byte >= 0x80 && first_byte <= 0xDF)) return DiffIntralineTokenKind::Word;
    if (model_is_digit(first_byte)) return DiffIntralineTokenKind::Number;
    if (model_is_whitespace(first_byte)) return DiffIntralineTokenKind::Whitespace;
    if (first_byte >= 0xE0) return DiffIntralineTokenKind::LongSequence;
    return DiffIntralineTokenKind::Other;
}

struct TokenCase {
    const char *tokens;   // the line with '|' between its tokens
    const char *kinds;    // one letter per token: Word, Number, Space, Long sequence, Other
};

static void test_tokens_table() {
    const TokenCase cases[] = {
        {"a", "W"},
        {"count", "W"},
        {"item|_|count", "WOW"},
        {"_|x1", "OW"},
        {"x1y2", "W"},
        {"line|Count", "WW"},
        {"get|HTTPResponse", "WW"},
        {"HTMLParser", "W"},
        {"a|BCd", "WW"},
        {"sha256Hash", "W"},
        {"MAX|_|SIZE", "WOW"},
        {"123", "N"},
        {"123|abc", "NW"},
        {"1|a1", "NW"},
        {"12|_|3", "NON"},
        {"a| |b", "WSW"},
        {"a|  \t |b", "WSW"},
        {" |a", "SW"},
        {"\t\t", "S"},
        {"foo|(|a1|,| |12|ab|)|;", "WOWOSNWOO"},
        {"x| |=| |0|x|FF|;", "WSOSNWWO"},
        {"3|.|14", "NON"},
        {"a|-|>|b", "WOOW"},
        {"+|+|+", "OOO"},
        {"\"|a| |b|\"", "OWSWO"},
        {"\xC3\xA9t\xC3\xA9", "W"},
        {"na\xC3\xAFve| |caf\xC3\xA9", "WSW"},
        {"\xE4\xB8\xAD|\xE6\x96\x87|1", "LLN"},
        {"1|\xE4\xB8\xAD|a", "NLW"},
        {"a\xC3\xA9|\xE4\xB8\xAD|\xC3\xA9", "WLW"},
        {"\xE2\x80\x9C|hello|\xE2\x80\x9D", "LWL"},
        {"\xF0\x9F\x98\x80|\xF0\x9F\x98\x81", "LL"},
        {"\x80\xBF\xC0", "W"},
        {"\xFF|\xFE\x80\x80\x80\x80|\xC3", "LLW"},
        {"a\x80|\xE4|b", "WLW"},
        {"a|\r", "WO"},
        {"\x01|\x7F|a", "OOW"},
        {"#|include| |<|a|.|h|>", "OWSOWOWO"},
    };
    for (const TokenCase &token_case : cases) {
        uint8_t line_bytes[64] = {};
        uint32_t expected_ends[64] = {};
        uint32_t expected_count = 0;
        uint32_t line_size = 0;
        for (const char *position = token_case.tokens; *position != 0; position += 1) {
            if (*position == '|') {
                expected_ends[expected_count] = line_size;
                expected_count += 1;
            } else {
                line_bytes[line_size] = (uint8_t)*position;
                line_size += 1;
            }
        }
        expected_ends[expected_count] = line_size;
        expected_count += 1;
        String line = {line_bytes, line_size};
        uint32_t offset = 0;
        uint32_t token_count = 0;
        bool is_as_expected = true;
        while (offset < line.size && token_count < expected_count) {
            DiffIntralineTokenKind kind = DiffIntralineTokenKind::Other;
            uint32_t end_offset = diff_intraline_token_end(line, offset, &kind);
            const char kind_letters[] = {'W', 'N', 'S', 'L', 'O'};
            is_as_expected = is_as_expected && end_offset == expected_ends[token_count] &&
                             kind_letters[(uint8_t)kind] == token_case.kinds[token_count];
            offset = end_offset;
            token_count += 1;
        }
        is_as_expected = is_as_expected && offset == line.size && token_count == expected_count;
        CHECK(is_as_expected);
        if (!is_as_expected) fprintf(stderr, "  token case \"%s\"\n", token_case.tokens);
    }
}

static void test_tokens_against_model() {
    // Few distinct bytes, so that every class meets every other class at every position.
    const uint8_t alphabet[] = {'a', 'z', 'A', 'Z', '_', '0', '9', ' ', '\t', '.', 0x80, 0xBF, 0xC3, 0xDF, 0xE0, 0xFF, 0x00};
    uint64_t seed = 0x7001;
    uint32_t round_count = memory_is_guarded() ? 2000 : 20000;
    uint64_t mismatch_count = 0;
    for (uint32_t round = 0; round < round_count; round += 1) {
        uint8_t line_bytes[48];
        uint64_t line_size = 1 + random_next(&seed) % sizeof(line_bytes);
        for (uint64_t index = 0; index < line_size; index += 1) {
            line_bytes[index] = alphabet[random_next(&seed) % sizeof(alphabet)];
        }
        String line = {line_bytes, line_size};
        uint32_t offset = 0;
        bool is_as_model = true;
        while (offset < line.size) {
            DiffIntralineTokenKind kind = DiffIntralineTokenKind::Other;
            uint32_t end_offset = diff_intraline_token_end(line, offset, &kind);
            is_as_model =
                is_as_model && end_offset > offset && end_offset <= line.size && kind == model_token_kind(line.data[offset]);
            if (end_offset <= offset || end_offset > line.size) break;
            for (uint32_t inner = offset + 1; inner < end_offset; inner += 1) {
                is_as_model = is_as_model && !model_is_token_start(line, inner);
            }
            is_as_model = is_as_model && (end_offset == line.size || model_is_token_start(line, end_offset));
            offset = end_offset;
        }
        if (!is_as_model) {
            if (mismatch_count == 0) fprintf(stderr, "  tokens differ from the model: seed 0x7001, round %u\n", round);
            mismatch_count += 1;
        }
    }
    CHECK(mismatch_count == 0);
}

static bool reference_splits_sequence(String line, uint32_t offset) {
    if (offset == 0 || offset >= line.size) return false;
    uint8_t byte = line.data[offset];
    return byte >= 0x80 && byte <= 0xBF && line.data[offset - 1] >= 0x80;
}

static bool ranges_are_well_formed(String line, const ByteRange *ranges, uint32_t range_count) {
    if (range_count > 0 && ranges == nullptr) return false;
    for (uint32_t index = 0; index < range_count; index += 1) {
        ByteRange range = ranges[index];
        if (range.start_offset >= range.end_offset || range.end_offset > line.size) return false;
        if (index > 0 && range.start_offset <= ranges[index - 1].end_offset) return false;
        if (reference_splits_sequence(line, range.start_offset) || reference_splits_sequence(line, range.end_offset)) {
            return false;
        }
    }
    return true;
}

// The bytes of `line` outside `ranges`, which must be well formed.
static String line_without_ranges(String line, const ByteRange *ranges, uint32_t range_count, Arena *arena) {
    uint8_t *kept = arena_allocate(arena, line.size + 1, 1);
    ASSERT(kept != nullptr);
    uint64_t kept_size = 0;
    uint32_t offset = 0;
    for (uint32_t index = 0; index <= range_count; index += 1) {
        uint32_t end_offset = index < range_count ? ranges[index].start_offset : (uint32_t)line.size;
        memcpy(kept + kept_size, line.data + offset, end_offset - offset);
        kept_size += end_offset - offset;
        if (index < range_count) offset = ranges[index].end_offset;
    }
    return {kept, kept_size};
}

// Everything the contract promises for any two lines. `scratch` is left as it was found.
static bool diff_has_properties(String base_line, String document_line, const IntralineDiff *diff, Arena *scratch) {
    if (!ranges_are_well_formed(base_line, diff->base_ranges, diff->base_range_count)) return false;
    if (!ranges_are_well_formed(document_line, diff->document_ranges, diff->document_range_count)) return false;
    uint64_t scratch_mark = scratch->used_size;
    String base_kept = line_without_ranges(base_line, diff->base_ranges, diff->base_range_count, scratch);
    String document_kept = line_without_ranges(document_line, diff->document_ranges, diff->document_range_count, scratch);
    bool is_equal = string_equals(base_kept, document_kept);
    arena_rewind(scratch, scratch_mark);
    return is_equal;
}

// Runs diff_intraline and checks the properties, and that the arena holds the ranges and nothing else.
static bool intraline_run(String base_line, String document_line, Arena *arena, Arena *scratch, IntralineDiff *diff) {
    uint64_t arena_mark = arena->used_size;
    if (!diff_intraline(base_line, document_line, arena, diff)) return false;
    uint64_t ranges_size = ((uint64_t)diff->base_range_count + diff->document_range_count) * sizeof(ByteRange);
    uint64_t used_size = arena->used_size - arena_mark;
    if (used_size < ranges_size || used_size > ranges_size + alignof(ByteRange)) return false;
    if (diff->base_range_count == 0 && diff->base_ranges != nullptr) return false;
    if (diff->document_range_count == 0 && diff->document_ranges != nullptr) return false;
    return diff_has_properties(base_line, document_line, diff, scratch);
}

static bool diff_equals(const IntralineDiff *diff, const ByteRange *base_ranges, uint32_t base_range_count,
                        const ByteRange *document_ranges, uint32_t document_range_count) {
    if (diff->base_range_count != base_range_count || diff->document_range_count != document_range_count) return false;
    for (uint32_t index = 0; index < base_range_count; index += 1) {
        if (diff->base_ranges[index].start_offset != base_ranges[index].start_offset) return false;
        if (diff->base_ranges[index].end_offset != base_ranges[index].end_offset) return false;
    }
    for (uint32_t index = 0; index < document_range_count; index += 1) {
        if (diff->document_ranges[index].start_offset != document_ranges[index].start_offset) return false;
        if (diff->document_ranges[index].end_offset != document_ranges[index].end_offset) return false;
    }
    return true;
}

static void line_print(const char *name, String line, const ByteRange *ranges, uint32_t range_count) {
    fprintf(stderr, "    %s (%llu bytes): ", name, (unsigned long long)line.size);
    for (uint64_t offset = 0; offset < line.size && offset < 400; offset += 1) {
        uint8_t byte = line.data[offset];
        if (byte >= 0x20 && byte < 0x7F && byte != '\\') {
            fprintf(stderr, "%c", byte);
        } else {
            fprintf(stderr, "\\x%02X", byte);
        }
    }
    fprintf(stderr, "\n      ranges:");
    for (uint32_t index = 0; index < range_count && index < 40; index += 1) {
        fprintf(stderr, " [%u, %u)", ranges[index].start_offset, ranges[index].end_offset);
    }
    fprintf(stderr, "\n");
}

static void diff_print(String base_line, String document_line, const IntralineDiff *diff) {
    line_print("base", base_line, diff->base_ranges, diff->base_range_count);
    line_print("document", document_line, diff->document_ranges, diff->document_range_count);
}

static void test_identical_and_empty_lines() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    IntralineDiff diff = {};
    String empty = {};
    String text = string_literal("    return item_count + 1;");

    CHECK(intraline_run(empty, empty, &arena, &scratch, &diff));
    CHECK(diff.base_range_count == 0 && diff.document_range_count == 0 && arena.used_size == 0);
    CHECK(intraline_run(text, text, &arena, &scratch, &diff));
    CHECK(diff.base_range_count == 0 && diff.document_range_count == 0 && arena.used_size == 0);

    ByteRange whole = {0, (uint32_t)text.size};
    CHECK(intraline_run(empty, text, &arena, &scratch, &diff));
    CHECK(diff_equals(&diff, nullptr, 0, &whole, 1));
    CHECK(intraline_run(text, empty, &arena, &scratch, &diff));
    CHECK(diff_equals(&diff, &whole, 1, nullptr, 0));

    arena_destroy(&arena);
    arena_destroy(&scratch);
}

struct MarkedLine {
    uint8_t bytes[128];
    uint64_t size;
    ByteRange ranges[16];
    uint32_t range_count;
};

// Reads a line written with its expected ranges in square brackets: "return [item_]count;".
static void marked_line_parse(MarkedLine *line, const char *marked) {
    *line = {};
    for (const char *position = marked; *position != 0; position += 1) {
        if (*position == '[') {
            line->ranges[line->range_count].start_offset = (uint32_t)line->size;
        } else if (*position == ']') {
            line->ranges[line->range_count].end_offset = (uint32_t)line->size;
            line->range_count += 1;
        } else {
            line->bytes[line->size] = (uint8_t)*position;
            line->size += 1;
        }
    }
}

struct TableCase {
    const char *name;
    const char *base;
    const char *document;
};

static void test_table() {
    const TableCase cases[] = {
        {"identical", "int count = 0;", "int count = 0;"},
        {"both empty", "", ""},
        {"base empty", "", "[return;]"},
        {"document empty", "[return;]", ""},
        {"renamed identifier", "int [count] = 0;", "int [total] = 0;"},
        {"count to item_count", "return count;", "return [item_]count;"},
        {"item_count to count", "return [item_]count;", "return count;"},
        {"word grown at its end", "getValue()", "getValue[s]()"},
        {"word changed at its start", "list.[add]Item(x)", "list.[remove]Item(x)"},
        {"word changed in its middle", "set_[top]_margin(4)", "set_[bottom]_margin(4)"},
        {"part of a name that shares a letter", "set_[left]_margin(4)", "set_[right]_margin(4)"},
        {"one letter of a word", "te[s]t", "te[x]t"},
        {"word with a digit", "[x1] = item[1]", "[x2] = item[2]"},
        {"changed number", "x = [100];", "x = [250];"},
        {"number grown by a digit", "x = 10;", "x = 10[0];"},
        {"number with one digit changed", "year = 202[3];", "year = 202[4];"},
        {"different number of the same size", "size = [16];", "size = [32];"},
        {"number to word", "x = [0];", "x = [zero];"},
        {"inserted argument", "foo(a, b);", "foo(a, [c, ]b);"},
        {"removed argument", "foo(a, [c, ]b);", "foo(a, b);"},
        {"swapped arguments", "foo([a], [b])", "foo([b], [a])"},
        {"two changed words", "a = [b] + [c];", "a = [d] + [e];"},
        {"changed operator", "a [+]= b;", "a [-]= b;"},
        {"deeper indentation", "  return x;", "  [    ]return x;"},
        {"shallower indentation", "  [    ]return x;", "  return x;"},
        {"tab character to spaces", "[\t]return x;", "[    ]return x;"},
        {"space run inside", "a [ ]b", "a b"},
        {"appended comment", "x = 1;", "x = 1;[ // one]"},
        {"appended semicolon", "return x", "return x[;]"},
        {"prepended keyword", "int x;", "[const ]int x;"},
        {"text inside a string", "print(\"hello\")", "print(\"hello[ world]\")"},
        {"completely different", "[return 0;]", "[int main() {]"},
        {"only punctuation in common", "[foo]([a]);", "[bar]([b]);"},
        {"few tokens in common", "[    flush(output);]", "[    while (is_running) {]"},
        {"different single words", "[alpha]", "[omega]"},
        {"whitespace only", "[\t]", "[  ]"},
        {"two-byte letter", "h[\xC3\xA9]llo", "h[\xC3\xA8]llo"},
        {"letter to two-byte letter", "gr\xC3\xB6[ss]e = 1", "gr\xC3\xB6[\xC3\x9F]e = 1"},
        {"word of three-byte characters", "\xE5\x90\x8D = \xE5\x80\xA4", "\xE5\x90\x8D = [\xE6\x95\xB0]\xE5\x80\xA4"},
        {"changed combining mark", "cafe[\xCC\x81] au lait", "cafe[\xCC\x80] au lait"},
        {"added combining mark", "cafe au lait", "cafe[\xCC\x81] au lait"},
        {"four-byte character", "ok [\xF0\x9F\x98\x80]", "ok [\xF0\x9F\x98\x81]"},
        {"second regional indicator of a flag", "\xF0\x9F\x87\xA9[\xF0\x9F\x87\xAA]", "\xF0\x9F\x87\xA9[\xF0\x9F\x87\xB0]"},
        {"stray continuation bytes",
         "[\x80\x80"
         "a] b",
         "[\x80\x80\x80"
         "a] b"},
        {"invalid byte between words", "ab[\xFF]cd = 1", "ab[ ]cd = 1"},
        {"text of three-byte characters", "// [\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E]\xE3\x81\xAE\xE7\xB7\xA8\xE9\x9B\x86",
         "// [\xE4\xB8\xAD\xE6\x96\x87]\xE3\x81\xAE\xE7\xB7\xA8\xE9\x9B\x86"},
        {"two characters of four changed", "[\xE4\xBB\x8A]\xE6\x97\xA5\xE3\x81\xAF[\xE5\xA4\xA9\xE6\xB0\x97]",
         "[\xE6\x98\x8E]\xE6\x97\xA5\xE3\x81\xAF[\xE9\x9B\xA8]"},
        {"unrelated text of three-byte characters",
         "[\xE8\xBF\x99\xE6\x98\xAF\xE4\xB8\x80\xE4\xB8\xAA\xE6\xB5\x8B\xE8\xAF\x95]",
         "[\xE5\xAE\x8C\xE5\x85\xA8\xE4\xB8\x8D\xE5\x90\x8C\xE7\x9A\x84\xE5\x8F\xA5\xE5\xAD\x90]"},
        {"typographic quotes", "s = \xE2\x80\x9Chello\xE2\x80\x9D", "s = \xE2\x80\x9Chello[ world]\xE2\x80\x9D"},

        // What a person would mark in edits of ordinary code and prose.
        {"both parts of a name", "return [g]et_item_[count](list);", "return [s]et_item_[size](list);"},
        {"part of a name", "parse_[line](reader, &line);", "parse_[file](reader, &line);"},
        {"part of a camel case name", "view->[first]Name = name;", "view->[last]Name = name;"},
        {"part added to a camel case name", "handler.onClick(event);", "handler.on[Double]Click(event);"},
        {"part of a constant", "DIFF_INTRALINE_[SIZE]_LIMIT", "DIFF_INTRALINE_[WORK]_LIMIT"},
        {"both names of an assignment", "self.[width] = [width]", "self.[height] = [height]"},
        {"name twice", "let user[Name] = getUser[Name]();", "let user[Id] = getUser[Id]();"},
        {"unrelated names", "[foo]_[bar](x);", "[baz]_[qux](x);"},
        {"similar words that are not narrowed", "const [result] = fetch(url);", "const [response] = fetch(url);"},
        {"word that grew", "draw(item);", "draw(item[s]);"},
        {"abbreviation written out", "[str] = text;", "[string] = text;"},
        {"name of one letter written out", "for (int [i] = 0; [i] < n; [i]++)",
         "for (int [index] = 0; [index] < n; [index]++)"},
        {"name of one letter that ends another name", "float x = [a];", "float x = [data];"},
        {"words that share only their ends", "items.[add](value);", "items.[append](value);"},
        {"letters swapped", "// Rec[ie]ve the next message", "// Rec[ei]ve the next message"},
        {"letter removed", "color = theme.colo[u]r;", "color = theme.color;"},
        {"short word", "printf(\"[Teh] quick fox\");", "printf(\"[The] quick fox\");"},
        {"case of a word", "[assert](count > 0);", "[ASSERT](count > 0);"},
        {"case of a letter", "[f]ooBar", "[F]ooBar"},
        {"number in a long line of one name", "x = 1000000;", "x = 1000000[0];"},
        {"digit of a fraction", "scale = 1.[5];", "scale = 1.[25];"},
        {"digit of a long fraction", "scale = 1.125;", "scale = 1.[0]125;"},
        {"hexadecimal digit", "mask = 0xFF[0]0;", "mask = 0xFF[F]0;"},
        {"part of a version", "version = \"1.2.[3]\";", "version = \"1.2.[10]\";"},
        {"number with a unit", "font-size: [12]px;", "font-size: [14]px;"},
        {"numbers in a list", "{1, 2, 3, [4], 5, 6, [7], 8},", "{1, 2, 3, [40], 5, 6, [70], 8},"},
        {"argument in the middle", "draw_text(list, position, color);", "draw_text(list, position, [text, ]color);"},
        {"argument at the end", "open(path);", "open(path[, flags]);"},
        {"argument extended", "memcpy(target, source, size);", "memcpy(target[ + offset], source, size);"},
        {"punctuation in a string", "title = \"Hello world\";", "title = \"Hello[,] world[!]\";"},
        {"words in a string", "message = \"File not found\";", "message = \"File [could ]not[ be] found\";"},
        {"part of a path", "path = \"/usr/[local/]bin\";", "path = \"/usr/bin\";"},
        {"condition extended", "if (count > 0) {", "if (count > 0[ && is_enabled]) {"},
        {"comparison added", "if (pointer) {", "if (pointer[ != nullptr]) {"},
        {"comment edited", "x = y; // [old] note", "x = y; // [new] note[ about y]"},
        {"trailing whitespace", "return value;[   ]", "return value;"},
        {"operator made longer", "if (a < b) {", "if (a <[=] b) {"},
        {"both characters of an operator", "x = a [&&] b;", "x = a [||] b;"},
        {"operator of another size", "p[->]next = q;", "p[.]next = q;"},
        {"operator moved", "[i]++;", "++[i];"},
        {"cast added", "size = text.size;", "size = [(uint32_t)]text.size;"},
        {"call wrapped", "value = compute(x);", "value = [clamp(]compute(x[), 0, 1]);"},
        {"word narrowed at the end of a longer run", "return getValue();", "return [this.]getValue[s]();"},
        {"word narrowed at the start of a longer run", "total = count;", "total = count[s.size];"},
        {"word kept at the end of a longer run", "x = [a.]count;", "x = [b->item_]count;"},
        {"type of a few letters in a longer run", "for ([int] i = 0; i < n; i++) {", "for ([size_t] i = 0; i < n; i++) {"},
        {"whitespace and word in one run", "return [ count];", "return [total];"},
        {"prose", "The quick [brown] fox jump[s] over the lazy dog.", "The quick [red] fox jump[ed] over the lazy dog[s]."},
        {"words in another order", "[alpha beta gamma delta]", "[delta gamma beta alpha]"},
        {"two words of two-byte letters", "\xD0\x9F\xD1\x80\xD0\xB8 \xD0\xBC\xD0\xB8\xD1\x80",
         "\xD0\x9F\xD1\x80\xD0\xB8[,] \xD0\xBC\xD0\xB8\xD1\x80[\xD1\x8B]"},
        {"unrelated lines", "[    return 0;]", "[int main() {]"},
        {"unrelated lines that share punctuation", "[#include <stdio.h>]", "[static int counter;]"},
    };
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    for (const TableCase &table_case : cases) {
        MarkedLine base = {};
        MarkedLine document = {};
        marked_line_parse(&base, table_case.base);
        marked_line_parse(&document, table_case.document);
        String base_line = {base.bytes, base.size};
        String document_line = {document.bytes, document.size};
        IntralineDiff diff = {};
        bool is_as_expected = intraline_run(base_line, document_line, &arena, &scratch, &diff) &&
                              diff_equals(&diff, base.ranges, base.range_count, document.ranges, document.range_count);
        CHECK(is_as_expected);
        if (!is_as_expected) {
            fprintf(stderr, "  table case \"%s\"\n", table_case.name);
            diff_print(base_line, document_line, &diff);
        }
        arena_rewind(&arena, 0);
    }
    arena_destroy(&arena);
    arena_destroy(&scratch);
}

struct RandomLine {
    uint8_t *bytes;
    uint64_t size;
    uint64_t capacity;
};

static RandomLine random_line_create(uint64_t capacity, Arena *arena) {
    RandomLine line = {};
    line.bytes = arena_allocate(arena, capacity, 1);
    ASSERT(line.bytes != nullptr);
    line.capacity = capacity;
    return line;
}

static String random_line_string(const RandomLine *line) {
    return {line->bytes, line->size};
}

static void random_line_append(RandomLine *line, String text) {
    if (text.size > line->capacity - line->size) return;
    if (text.size > 0) memcpy(line->bytes + line->size, text.data, text.size);
    line->size += text.size;
}

// Any bytes, from an alphabet small enough that the two lines of a pair share runs, with every
// kind of UTF-8 byte in it.
static void random_line_append_bytes(RandomLine *line, uint64_t size, uint64_t *random_state) {
    const uint8_t alphabet[] = {'a', 'b', '_', '1', ' ', '(', 0x80, 0xBF, 0xC3, 0xA9, 0xE4, 0xF0, 0xFF, 0x00};
    for (uint64_t index = 0; index < size; index += 1) {
        uint8_t byte = alphabet[random_next(random_state) % sizeof(alphabet)];
        random_line_append(line, {&byte, 1});
    }
}

static void random_line_append_tokens(RandomLine *line, uint64_t token_count, uint64_t *random_state) {
    const String vocabulary[] = {
        string_literal("count"),     string_literal("item_count"),
        string_literal("x"),         string_literal("i"),
        string_literal("foo"),       string_literal("food"),
        string_literal("0"),         string_literal("42"),
        string_literal("100"),       string_literal(" "),
        string_literal(" "),         string_literal("  "),
        string_literal("\t"),        string_literal("("),
        string_literal(")"),         string_literal(","),
        string_literal(";"),         string_literal("="),
        string_literal("."),         string_literal("->"),
        string_literal("\xC3\xA9"),  string_literal("\xE4\xB8\xAD\xE6\x96\x87"),
        string_literal("e\xCC\x81"), string_literal("e\xCC\x80"),
        string_literal("\x80"),      string_literal("\xBF\xBF"),
    };
    for (uint64_t index = 0; index < token_count; index += 1) {
        random_line_append(line, vocabulary[random_next(random_state) % (sizeof(vocabulary) / sizeof(vocabulary[0]))]);
    }
}

// `line` becomes `source` with `edit_count` byte ranges replaced by short random texts.
static void random_line_set_edited(RandomLine *line, const RandomLine *source, uint64_t edit_count, uint64_t *random_state,
                                   Arena *scratch) {
    uint64_t scratch_mark = scratch->used_size;
    RandomLine inserted = random_line_create(64, scratch);
    RandomLine edited = random_line_create(line->capacity, scratch);
    line->size = 0;
    random_line_append(line, random_line_string(source));
    for (uint64_t edit = 0; edit < edit_count; edit += 1) {
        inserted.size = 0;
        if (random_next(random_state) % 2 == 0) {
            random_line_append_tokens(&inserted, random_next(random_state) % 4, random_state);
        } else {
            random_line_append_bytes(&inserted, random_next(random_state) % 4, random_state);
        }
        uint64_t start_offset = random_next(random_state) % (line->size + 1);
        uint64_t removed_size = minimum<uint64_t>(random_next(random_state) % 6, line->size - start_offset);
        if (line->size - removed_size + inserted.size > line->capacity) continue;
        edited.size = 0;
        random_line_append(&edited, {line->bytes, start_offset});
        random_line_append(&edited, random_line_string(&inserted));
        random_line_append(&edited, {line->bytes + start_offset + removed_size, line->size - start_offset - removed_size});
        line->size = 0;
        random_line_append(line, random_line_string(&edited));
    }
    arena_rewind(scratch, scratch_mark);
}

static bool diff_is_whole_lines(String base_line, String document_line, const IntralineDiff *diff) {
    ByteRange base_whole = {0, (uint32_t)base_line.size};
    ByteRange document_whole = {0, (uint32_t)document_line.size};
    return diff_equals(diff, &base_whole, base_line.size > 0 ? 1 : 0, &document_whole, document_line.size > 0 ? 1 : 0);
}

// What the contract promises when the work limit is reached: one range per line between the
// common prefix and the common suffix, neither of which splits a UTF-8 sequence.
static bool diff_is_between_common_ends(String base_line, String document_line, const IntralineDiff *diff) {
    uint32_t shorter_size = (uint32_t)minimum(base_line.size, document_line.size);
    uint32_t prefix_size = 0;
    while (prefix_size < shorter_size && base_line.data[prefix_size] == document_line.data[prefix_size]) prefix_size += 1;
    while (reference_splits_sequence(base_line, prefix_size) || reference_splits_sequence(document_line, prefix_size)) {
        prefix_size -= 1;
    }
    uint32_t suffix_size = 0;
    while (suffix_size < shorter_size - prefix_size &&
           base_line.data[base_line.size - suffix_size - 1] == document_line.data[document_line.size - suffix_size - 1]) {
        suffix_size += 1;
    }
    while (suffix_size > 0 && (reference_splits_sequence(base_line, (uint32_t)base_line.size - suffix_size) ||
                               reference_splits_sequence(document_line, (uint32_t)document_line.size - suffix_size))) {
        suffix_size -= 1;
    }
    ByteRange base_range = {prefix_size, (uint32_t)base_line.size - suffix_size};
    ByteRange document_range = {prefix_size, (uint32_t)document_line.size - suffix_size};
    return diff_equals(diff, &base_range, base_range.end_offset > base_range.start_offset ? 1 : 0, &document_range,
                       document_range.end_offset > document_range.start_offset ? 1 : 0);
}

struct RandomPairCounts {
    uint32_t whole_lines_count;
    uint32_t between_common_ends_count;
    uint32_t judged_count;
};

struct ModelTokens {
    uint64_t *hashes;
    uint32_t *offsets;   // token_count + 1
    uint32_t token_count;
};

static ModelTokens model_tokens_create(String line, Arena *arena) {
    ModelTokens tokens = {};
    tokens.hashes = arena_allocate_array<uint64_t>(arena, line.size);
    tokens.offsets = arena_allocate_array<uint32_t>(arena, line.size + 1);
    ASSERT(tokens.hashes != nullptr && tokens.offsets != nullptr);
    for (uint32_t offset = 0; offset < line.size; offset += 1) {
        if (!model_is_token_start(line, offset)) continue;
        tokens.offsets[tokens.token_count] = offset;
        tokens.token_count += 1;
    }
    tokens.offsets[tokens.token_count] = (uint32_t)line.size;
    for (uint32_t index = 0; index < tokens.token_count; index += 1) {
        tokens.hashes[index] =
            hash_bytes(line.data + tokens.offsets[index], tokens.offsets[index + 1] - tokens.offsets[index]);
    }
    return tokens;
}

static uint32_t model_tokens_marked_count(const ModelTokens *tokens, const ByteRange *ranges, uint32_t range_count) {
    uint32_t marked_count = 0;
    uint32_t range_index = 0;
    for (uint32_t index = 0; index < tokens->token_count; index += 1) {
        while (range_index < range_count && ranges[range_index].end_offset <= tokens->offsets[index]) range_index += 1;
        if (range_index < range_count && ranges[range_index].start_offset < tokens->offsets[index + 1]) marked_count += 1;
    }
    return marked_count;
}

// The oracle for the comparison of tokens: the textbook table of longest common subsequences
// gives the size of a shortest edit script, and the ranges may not mark more tokens than that.
// Not for diffs that fell back to whole lines or to the part between the common ends.
static bool diff_marks_no_more_than_needed(String base_line, String document_line, const IntralineDiff *diff,
                                           Arena *scratch) {
    uint64_t scratch_mark = scratch->used_size;
    ModelTokens base = model_tokens_create(base_line, scratch);
    ModelTokens document = model_tokens_create(document_line, scratch);
    uint32_t *previous_row = arena_allocate_array<uint32_t>(scratch, (uint64_t)document.token_count + 1);
    uint32_t *row = arena_allocate_array<uint32_t>(scratch, (uint64_t)document.token_count + 1);
    ASSERT(previous_row != nullptr && row != nullptr);
    for (uint32_t base_index = 0; base_index < base.token_count; base_index += 1) {
        for (uint32_t document_index = 0; document_index < document.token_count; document_index += 1) {
            row[document_index + 1] = base.hashes[base_index] == document.hashes[document_index]
                                          ? previous_row[document_index] + 1
                                          : maximum(previous_row[document_index + 1], row[document_index]);
        }
        uint32_t *swapped = previous_row;
        previous_row = row;
        row = swapped;
    }
    uint32_t edit_count = base.token_count + document.token_count - 2 * previous_row[document.token_count];
    uint32_t marked_count = model_tokens_marked_count(&base, diff->base_ranges, diff->base_range_count) +
                            model_tokens_marked_count(&document, diff->document_ranges, diff->document_range_count);
    arena_rewind(scratch, scratch_mark);
    return marked_count <= edit_count;
}

// Counts how the diff came out and, where it is the result of comparing tokens, holds it against the oracle.
static bool diff_judge(String base_line, String document_line, const IntralineDiff *diff, bool may_reach_work_limit,
                       Arena *scratch, RandomPairCounts *counts) {
    if (diff_is_whole_lines(base_line, document_line, diff)) {
        counts->whole_lines_count += 1;
        return true;
    }
    if (may_reach_work_limit && diff_is_between_common_ends(base_line, document_line, diff)) {
        counts->between_common_ends_count += 1;
        return true;
    }
    counts->judged_count += 1;
    return diff_marks_no_more_than_needed(base_line, document_line, diff, scratch);
}

// `line` becomes `source` with random tokens inserted between its bytes, many more than it has.
static void random_line_set_grown(RandomLine *line, const RandomLine *source, uint64_t *random_state) {
    line->size = 0;
    for (uint64_t offset = 0; offset < source->size; offset += 1) {
        random_line_append(line, {source->bytes + offset, 1});
        if (random_next(random_state) % 4 == 0)
            random_line_append_tokens(line, 1 + random_next(random_state) % 6, random_state);
    }
}

// One random pair of lines of up to `size_limit` bytes; false when a property is broken. Two lines
// of up to 120 bytes cannot use up the work limit: 240 tokens are at most 240 rounds of at most
// 241 diagonals, each of which steps over at most 120 pairs of equal tokens in total.
static bool random_pair_check(uint64_t seed, uint64_t size_limit, Arena *arena, Arena *scratch, RandomPairCounts *counts) {
    uint64_t random_state = seed;
    uint64_t arena_mark = arena->used_size;
    uint64_t scratch_mark = scratch->used_size;
    RandomLine base = random_line_create(size_limit, scratch);
    RandomLine document = random_line_create(size_limit, scratch);
    uint64_t generator = random_next(&random_state) % 5;
    uint64_t base_size = random_next(&random_state) % (size_limit + 1);
    uint64_t document_size = random_next(&random_state) % (size_limit + 1);
    uint64_t edit_count = 1 + random_next(&random_state) % (3 + size_limit / 256);
    if (generator == 0) {
        random_line_append_bytes(&base, base_size, &random_state);
        random_line_append_bytes(&document, document_size, &random_state);
    } else if (generator == 1) {
        random_line_append_tokens(&base, base_size / 3, &random_state);
        random_line_append_tokens(&document, document_size / 3, &random_state);
    } else if (generator == 2) {
        random_line_append_tokens(&base, base_size / 3, &random_state);
        random_line_set_edited(&document, &base, edit_count, &random_state, scratch);
    } else if (generator == 3) {
        random_line_append_bytes(&base, base_size, &random_state);
        random_line_set_edited(&document, &base, edit_count, &random_state, scratch);
    } else {
        random_line_append_tokens(&base, base_size / 24, &random_state);
        random_line_set_grown(&document, &base, &random_state);
    }
    String base_line = random_line_string(&base);
    String document_line = random_line_string(&document);
    bool may_reach_work_limit = size_limit > 120;
    IntralineDiff diff = {};
    bool is_correct = intraline_run(base_line, document_line, arena, scratch, &diff) &&
                      diff_judge(base_line, document_line, &diff, may_reach_work_limit, scratch, counts);
    // The same pair gives the same ranges again, and the mirrored pair is held to the same promises.
    IntralineDiff again = {};
    is_correct =
        is_correct && intraline_run(base_line, document_line, arena, scratch, &again) &&
        diff_equals(&again, diff.base_ranges, diff.base_range_count, diff.document_ranges, diff.document_range_count);
    IntralineDiff mirrored = {};
    is_correct = is_correct && intraline_run(document_line, base_line, arena, scratch, &mirrored) &&
                 diff_judge(document_line, base_line, &mirrored, may_reach_work_limit, scratch, counts);
    if (!is_correct) {
        fprintf(stderr, "  random pair failed: seed 0x%llx, size limit %llu\n", (unsigned long long)seed,
                (unsigned long long)size_limit);
        diff_print(base_line, document_line, &diff);
        diff_print(document_line, base_line, &mirrored);
    }
    arena_rewind(arena, arena_mark);
    arena_rewind(scratch, scratch_mark);
    return is_correct;
}

static void test_random_pairs() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    constexpr uint64_t SEED = 0x1d1ff;
    uint32_t round_count = memory_is_guarded() ? 40000 : 200000;
    uint64_t failure_count = 0;
    RandomPairCounts counts = {};
    for (uint32_t round = 0; round < round_count && failure_count < 3; round += 1) {
        if (!random_pair_check(SEED + round, 40 + round % 81, &arena, &scratch, &counts)) failure_count += 1;
    }
    CHECK(failure_count == 0);
    CHECK(counts.between_common_ends_count == 0);
    CHECK(counts.judged_count > round_count / 4 && counts.whole_lines_count > round_count / 100);
    arena_destroy(&arena);
    arena_destroy(&scratch);
}

static void test_random_long_pairs() {
    Arena arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    constexpr uint64_t SEED = 0x10a6;
    uint32_t round_count = memory_is_guarded() ? 45 : 150;
    uint64_t failure_count = 0;
    RandomPairCounts counts = {};
    for (uint32_t round = 0; round < round_count && failure_count < 3; round += 1) {
        uint64_t size_limit = round % 3 == 0 ? DIFF_INTRALINE_SIZE_LIMIT : 600 + 37 * round;
        if (!random_pair_check(SEED + round, size_limit, &arena, &scratch, &counts)) failure_count += 1;
    }
    CHECK(failure_count == 0);
    printf("random long pairs: %u whole lines, %u between the common ends, %u compared with the oracle\n",
           counts.whole_lines_count, counts.between_common_ends_count, counts.judged_count);
    arena_destroy(&arena);
    arena_destroy(&scratch);
}

// With every amount of free memory the call either fails and leaves the arena as it was, or
// returns what it returns in an empty arena.
static void arena_full_check(String base_line, String document_line) {
    Arena reference_arena = arena_create(TEST_ARENA_SIZE);
    Arena scratch = arena_create(TEST_ARENA_SIZE);
    IntralineDiff expected = {};
    CHECK(intraline_run(base_line, document_line, &reference_arena, &scratch, &expected));

    Arena arena = arena_create(TEST_ARENA_SIZE);
    bool has_succeeded = false;
    uint64_t free_size = 0;
    while (free_size <= DIFF_INTRALINE_ARENA_SIZE) {
        uint64_t filled_size = arena.reserved_size - free_size;
        CHECK(arena_allocate(&arena, filled_size, 1) != nullptr);
        IntralineDiff diff = {};
        diff.base_range_count = 7;
        bool is_done = diff_intraline(base_line, document_line, &arena, &diff);
        if (is_done) {
            has_succeeded = true;
            CHECK(diff_has_properties(base_line, document_line, &diff, &scratch));
            CHECK(diff_equals(&diff, expected.base_ranges, expected.base_range_count, expected.document_ranges,
                              expected.document_range_count));
        } else {
            CHECK(!has_succeeded);
            CHECK(arena.used_size == filled_size);
            CHECK(diff.base_ranges == nullptr && diff.base_range_count == 0);
            CHECK(diff.document_ranges == nullptr && diff.document_range_count == 0);
        }
        arena_rewind(&arena, 0);
        // Every size up to a few ranges, then growing steps up to the stated need.
        free_size += free_size < 96 ? 1 : free_size / 3;
    }
    CHECK(has_succeeded);
    CHECK(arena_allocate(&arena, arena.reserved_size - DIFF_INTRALINE_ARENA_SIZE, 1) != nullptr);
    IntralineDiff diff = {};
    CHECK(diff_intraline(base_line, document_line, &arena, &diff));

    arena_destroy(&arena);
    arena_destroy(&scratch);
    arena_destroy(&reference_arena);
}

static void test_arena_full() {
    arena_full_check(string_literal("int count = 0;"), string_literal("int item_count = 10;"));
    arena_full_check(string_literal("a b c d e f g h"), string_literal("a x c y e z g w"));
    arena_full_check(string_literal(""), string_literal("added"));
    arena_full_check(string_literal("same"), string_literal("same"));
}

static void random_line_append_repeated(RandomLine *line, String text, uint64_t size) {
    while (line->size + text.size <= size) random_line_append(line, text);
}

// Average time of one call in nanoseconds, by the clock and by the processor time of this thread.
// The arena is left as it was found.
static TestTimes intraline_measure(String base_line, String document_line, Arena *arena) {
    uint32_t repeat_count = memory_is_guarded() ? 2 : 200;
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

// Fifty times what the slowest call at the limits took when it was measured (0.4 ms optimized,
// 5 ms in the debug build): only work that the limits do not bound at all gets there.
#ifdef NDEBUG
constexpr uint64_t INTRALINE_TIME_BOUND_NANOSECONDS = 20 * 1000 * 1000;
#else
constexpr uint64_t INTRALINE_TIME_BOUND_NANOSECONDS = 250 * 1000 * 1000;
#endif

static void intraline_report_time(const char *name, String base_line, String document_line, Arena *arena) {
    TestTimes times = intraline_measure(base_line, document_line, arena);
    printf("diff_intraline, %s: %llu ns\n", name, (unsigned long long)times.clock_nanoseconds);
    CHECK(memory_is_guarded() || times.thread_nanoseconds < INTRALINE_TIME_BOUND_NANOSECONDS);
}

struct TestArenas {
    Arena arena;
    Arena scratch;
};

static TestArenas test_arenas_create() {
    return {arena_create(TEST_ARENA_SIZE), arena_create(TEST_ARENA_SIZE)};
}

static void test_arenas_destroy(TestArenas *arenas) {
    arena_destroy(&arenas->arena);
    arena_destroy(&arenas->scratch);
}

static void test_work_limit() {
    TestArenas arenas = test_arenas_create();
    // Between a long common start and end, two thousand words on each side of which few are equal:
    // far more edits than the work limit allows to find.
    RandomLine base = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    RandomLine document = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    String common_start = string_literal("static const uint32_t table_of_many_values[] = { ");
    String common_end = string_literal(" }; // the end of the table of many values");
    uint64_t random_state = 0x3017;
    random_line_append_repeated(&base, common_start, 4000);
    random_line_append_repeated(&document, common_start, 4000);
    for (uint32_t index = 0; index < 2000; index += 1) {
        uint8_t base_word[3] = {(uint8_t)('a' + random_next(&random_state) % 26),
                                (uint8_t)('a' + random_next(&random_state) % 26), ' '};
        uint8_t document_word[3] = {(uint8_t)('A' + random_next(&random_state) % 26),
                                    (uint8_t)('a' + random_next(&random_state) % 26), ' '};
        random_line_append(&base, {base_word, 3});
        if (index % 2 == 0) random_line_append(&document, {document_word, 3});
    }
    uint64_t base_middle_end = base.size;
    uint64_t document_middle_end = document.size;
    random_line_append_repeated(&base, common_end, base.size + 3000);
    random_line_append_repeated(&document, common_end, document.size + 3000);

    IntralineDiff diff = {};
    CHECK(intraline_run(random_line_string(&base), random_line_string(&document), &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_is_between_common_ends(random_line_string(&base), random_line_string(&document), &diff));
    CHECK(diff.base_range_count == 1 && diff.document_range_count == 1);
    if (diff.base_range_count == 1 && diff.document_range_count == 1) {
        // The last space of each middle belongs to the common suffix.
        CHECK(diff.base_ranges[0].start_offset == 3969 && diff.base_ranges[0].end_offset == base_middle_end - 1);
        CHECK(diff.document_ranges[0].start_offset == 3969 && diff.document_ranges[0].end_offset == document_middle_end - 1);
    }
    intraline_report_time("work limit reached between a common start and end", random_line_string(&base),
                          random_line_string(&document), &arenas.arena);
    test_arenas_destroy(&arenas);
}

static void test_lines_above_size_limit() {
    TestArenas arenas = test_arenas_create();
    RandomLine above_limit = random_line_create(DIFF_INTRALINE_SIZE_LIMIT + 1, &arenas.scratch);
    random_line_append_repeated(&above_limit, string_literal("a"), DIFF_INTRALINE_SIZE_LIMIT + 1);
    String above_limit_line = random_line_string(&above_limit);
    String at_limit_line = {above_limit.bytes, DIFF_INTRALINE_SIZE_LIMIT};
    String short_line = string_literal("a");
    IntralineDiff diff = {};

    CHECK(intraline_run(above_limit_line, short_line, &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_is_whole_lines(above_limit_line, short_line, &diff));
    CHECK(intraline_run(short_line, above_limit_line, &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_is_whole_lines(short_line, above_limit_line, &diff));
    CHECK(intraline_run(above_limit_line, above_limit_line, &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_is_whole_lines(above_limit_line, above_limit_line, &diff));
    CHECK(intraline_run(String{}, above_limit_line, &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff.base_range_count == 0 && diff.document_range_count == 1);

    // At the limit the lines are compared.
    CHECK(intraline_run(at_limit_line, above_limit_line, &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_is_whole_lines(at_limit_line, above_limit_line, &diff));
    String below_limit_line = {above_limit.bytes, DIFF_INTRALINE_SIZE_LIMIT - 1};
    CHECK(intraline_run(at_limit_line, below_limit_line, &arenas.arena, &arenas.scratch, &diff));
    ByteRange removed = {DIFF_INTRALINE_SIZE_LIMIT - 1, DIFF_INTRALINE_SIZE_LIMIT};
    CHECK(diff_equals(&diff, &removed, 1, nullptr, 0));
    test_arenas_destroy(&arenas);
}

// The smallest free size of an arena with which the call succeeds.
static uint64_t intraline_arena_need(String base_line, String document_line, Arena *arena) {
    uint64_t low = 0;
    uint64_t high = arena->reserved_size;
    while (low < high) {
        uint64_t free_size = low + (high - low) / 2;
        arena_rewind(arena, 0);
        CHECK(arena_allocate(arena, arena->reserved_size - free_size, 1) != nullptr);
        IntralineDiff diff = {};
        if (diff_intraline(base_line, document_line, arena, &diff)) {
            high = free_size;
        } else {
            low = free_size + 1;
        }
    }
    arena_rewind(arena, 0);
    return low;
}

// The shapes of lines that need the most working memory, each array at its largest.
static void test_arena_need() {
    TestArenas arenas = test_arenas_create();
    RandomLine base = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    RandomLine document = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    const String shapes[][2] = {
        {string_literal("+-"), string_literal("*/")},           {string_literal("+-*"), string_literal("-+*")},
        {string_literal("ab.cd,"), string_literal("ef.gh;")},   {string_literal("ab cd "), string_literal("cd ab ab ")},
        {string_literal("12ab  "), string_literal("34cd\t\t")},
    };
    uint64_t largest_need = 0;
    for (const String *shape : shapes) {
        base.size = 0;
        document.size = 0;
        random_line_append_repeated(&base, shape[0], DIFF_INTRALINE_SIZE_LIMIT);
        random_line_append_repeated(&document, shape[1], DIFF_INTRALINE_SIZE_LIMIT);
        IntralineDiff diff = {};
        CHECK(
            intraline_run(random_line_string(&base), random_line_string(&document), &arenas.arena, &arenas.scratch, &diff));
        arena_rewind(&arenas.arena, 0);
        largest_need = maximum(
            largest_need, intraline_arena_need(random_line_string(&base), random_line_string(&document), &arenas.arena));
    }
    // Words that are all different fill the table of interned tokens.
    base.size = 0;
    document.size = 0;
    for (uint32_t index = 0; base.size + 3 <= DIFF_INTRALINE_SIZE_LIMIT; index += 1) {
        uint8_t base_word[3] = {(uint8_t)('a' + index % 26), (uint8_t)(0x80 + index / 26 % 128), '.'};
        uint8_t document_word[3] = {(uint8_t)('A' + index % 26), (uint8_t)(0x80 + index / 26 % 128), '.'};
        random_line_append(&base, {base_word, 3});
        random_line_append(&document, {document_word, 3});
    }
    largest_need =
        maximum(largest_need, intraline_arena_need(random_line_string(&base), random_line_string(&document), &arenas.arena));
    printf("diff_intraline, largest need of arena found: %llu bytes of %llu\n", (unsigned long long)largest_need,
           (unsigned long long)DIFF_INTRALINE_ARENA_SIZE);
    CHECK(largest_need <= DIFF_INTRALINE_ARENA_SIZE);
    test_arenas_destroy(&arenas);
}

static void test_pathological_repeated_character() {
    TestArenas arenas = test_arenas_create();
    RandomLine line = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    random_line_append_repeated(&line, string_literal("a"), DIFF_INTRALINE_SIZE_LIMIT);
    String longer = random_line_string(&line);
    String shorter = {line.bytes, line.size - 1};
    ByteRange last_byte = {DIFF_INTRALINE_SIZE_LIMIT - 1, DIFF_INTRALINE_SIZE_LIMIT};
    IntralineDiff diff = {};
    CHECK(intraline_run(longer, shorter, &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_equals(&diff, &last_byte, 1, nullptr, 0));
    CHECK(intraline_run(shorter, longer, &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_equals(&diff, nullptr, 0, &last_byte, 1));
    intraline_report_time("16 KB of one character against one byte less", longer, shorter, &arenas.arena);

    // The same with a separator, so that the repeated character is thousands of equal tokens.
    line.size = 0;
    random_line_append_repeated(&line, string_literal("a "), DIFF_INTRALINE_SIZE_LIMIT);
    longer = random_line_string(&line);
    shorter = {line.bytes, line.size - 2};
    CHECK(intraline_run(longer, shorter, &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff.base_range_count == 1 && diff.document_range_count == 0);
    CHECK(diff.base_range_count == 1 && diff.base_ranges[0].end_offset - diff.base_ranges[0].start_offset == 2);
    intraline_report_time("16 KB of one repeated word against one word less", longer, shorter, &arenas.arena);
    test_arenas_destroy(&arenas);
}

static void test_pathological_random_lines() {
    TestArenas arenas = test_arenas_create();
    RandomLine base = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    RandomLine document = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    uint64_t random_state = 0x4a11;
    for (uint32_t index = 0; index < DIFF_INTRALINE_SIZE_LIMIT; index += 1) {
        base.bytes[index] = (uint8_t)random_next(&random_state);
        document.bytes[index] = (uint8_t)random_next(&random_state);
    }
    base.size = DIFF_INTRALINE_SIZE_LIMIT;
    document.size = DIFF_INTRALINE_SIZE_LIMIT;
    IntralineDiff diff = {};
    CHECK(intraline_run(random_line_string(&base), random_line_string(&document), &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_is_whole_lines(random_line_string(&base), random_line_string(&document), &diff));
    intraline_report_time("two random 16 KB lines of any bytes", random_line_string(&base), random_line_string(&document),
                          &arenas.arena);

    base.size = 0;
    document.size = 0;
    random_line_append_tokens(&base, DIFF_INTRALINE_SIZE_LIMIT, &random_state);
    random_line_append_tokens(&document, DIFF_INTRALINE_SIZE_LIMIT, &random_state);
    CHECK(base.size > DIFF_INTRALINE_SIZE_LIMIT - 16 && document.size > DIFF_INTRALINE_SIZE_LIMIT - 16);
    CHECK(intraline_run(random_line_string(&base), random_line_string(&document), &arenas.arena, &arenas.scratch, &diff));
    intraline_report_time("two random 16 KB lines of few different tokens", random_line_string(&base),
                          random_line_string(&document), &arenas.arena);
    test_arenas_destroy(&arenas);
}

static void test_pathological_alternating_tokens() {
    TestArenas arenas = test_arenas_create();
    RandomLine line = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    RandomLine other = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    random_line_append_repeated(&line, string_literal("a b "), DIFF_INTRALINE_SIZE_LIMIT);
    String base_line = random_line_string(&line);
    IntralineDiff diff = {};

    // Shifted by one byte: the first token is gone.
    String shifted_by_one = {line.bytes + 1, line.size - 1};
    ByteRange first_byte = {0, 1};
    CHECK(intraline_run(base_line, shifted_by_one, &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_equals(&diff, &first_byte, 1, nullptr, 0));
    intraline_report_time("16 KB of \"a b a b\" against the same shifted by one byte", base_line, shifted_by_one,
                          &arenas.arena);

    // Shifted by one byte and as long as before: a token is gone at the start and one is added at the end.
    random_line_append(&other, shifted_by_one);
    random_line_append(&other, string_literal("a"));
    CHECK(intraline_run(base_line, random_line_string(&other), &arenas.arena, &arenas.scratch, &diff));
    ByteRange last_byte = {DIFF_INTRALINE_SIZE_LIMIT - 1, DIFF_INTRALINE_SIZE_LIMIT};
    CHECK(diff_equals(&diff, &first_byte, 1, &last_byte, 1));
    intraline_report_time("16 KB of \"a b a b\" against \" b a b a\"", base_line, random_line_string(&other), &arenas.arena);

    // Shifted by one word: every diagonal the search visits holds matches.
    other.size = 0;
    random_line_append_repeated(&other, string_literal("b a "), DIFF_INTRALINE_SIZE_LIMIT);
    CHECK(intraline_run(base_line, random_line_string(&other), &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff.base_range_count == 1 && diff.document_range_count == 1);
    CHECK(diff_marks_no_more_than_needed(base_line, random_line_string(&other), &diff, &arenas.scratch));
    intraline_report_time("16 KB of \"a b a b\" against \"b a b a\"", base_line, random_line_string(&other), &arenas.arena);

    // Every second word differs: thousands of edits, more than the work limit allows to find, and
    // between the common ends lies all but the first word.
    other.size = 0;
    random_line_append_repeated(&other, string_literal("a c "), DIFF_INTRALINE_SIZE_LIMIT);
    CHECK(intraline_run(base_line, random_line_string(&other), &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_is_whole_lines(base_line, random_line_string(&other), &diff));
    intraline_report_time("16 KB of \"a b a b\" against \"a c a c\"", base_line, random_line_string(&other), &arenas.arena);
    test_arenas_destroy(&arenas);
}

static void test_pathological_multi_byte_lines() {
    TestArenas arenas = test_arenas_create();
    RandomLine base = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    RandomLine document = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    uint64_t random_state = 0x7e57;
    // Three-byte characters from U+4E00 on; the lines differ in one character in the middle.
    while (base.size + 3 <= DIFF_INTRALINE_SIZE_LIMIT) {
        uint8_t character[3] = {0xE4, (uint8_t)(0xB8 + random_next(&random_state) % 8),
                                (uint8_t)(0x80 + random_next(&random_state) % 64)};
        random_line_append(&base, {character, 3});
    }
    random_line_append(&document, random_line_string(&base));
    uint32_t changed_offset = 3 * 2000;
    document.bytes[changed_offset + 2] = document.bytes[changed_offset + 2] == 0x80 ? 0x81 : 0x80;
    ByteRange changed = {changed_offset, changed_offset + 3};
    IntralineDiff diff = {};
    CHECK(intraline_run(random_line_string(&base), random_line_string(&document), &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_equals(&diff, &changed, 1, &changed, 1));
    intraline_report_time("16 KB of three-byte characters, one changed", random_line_string(&base),
                          random_line_string(&document), &arenas.arena);

    // Two different lines of such characters are one word each, with nothing in common.
    for (uint32_t offset = 0; offset < document.size; offset += 3) {
        document.bytes[offset + 1] = (uint8_t)(0xB8 + random_next(&random_state) % 8);
        document.bytes[offset + 2] = (uint8_t)(0x80 + random_next(&random_state) % 64);
    }
    document.bytes[1] = base.bytes[1] == 0xB8 ? 0xB9 : 0xB8;
    document.bytes[document.size - 1] = base.bytes[base.size - 1] == 0x80 ? 0x81 : 0x80;
    CHECK(intraline_run(random_line_string(&base), random_line_string(&document), &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff_is_whole_lines(random_line_string(&base), random_line_string(&document), &diff));
    intraline_report_time("two different 16 KB lines of three-byte characters", random_line_string(&base),
                          random_line_string(&document), &arenas.arena);

    // Words of two-byte characters with spaces: many multi-byte tokens, a few of them changed.
    base.size = 0;
    document.size = 0;
    for (uint32_t index = 0; base.size + 7 <= DIFF_INTRALINE_SIZE_LIMIT; index += 1) {
        uint8_t word[7] = {
            0xD0, (uint8_t)(0x90 + random_next(&random_state) % 32), 0xD0, (uint8_t)(0x90 + random_next(&random_state) % 32),
            0xD0, (uint8_t)(0x90 + random_next(&random_state) % 32), ' '};
        random_line_append(&base, {word, 7});
        if (index % 300 == 150) word[3] = word[3] == 0x90 ? 0x91 : 0x90;
        random_line_append(&document, {word, 7});
    }
    CHECK(intraline_run(random_line_string(&base), random_line_string(&document), &arenas.arena, &arenas.scratch, &diff));
    CHECK(diff.base_range_count == 8 && diff.document_range_count == 8);
    for (uint32_t index = 0; index < diff.base_range_count && index < diff.document_range_count; index += 1) {
        CHECK(diff.base_ranges[index].start_offset == 7 * (150 + 300 * index) + 2);
        CHECK(diff.base_ranges[index].end_offset == diff.base_ranges[index].start_offset + 2);
        CHECK(diff.document_ranges[index].start_offset == diff.base_ranges[index].start_offset);
        CHECK(diff.document_ranges[index].end_offset == diff.base_ranges[index].end_offset);
    }
    intraline_report_time("16 KB of words of two-byte characters, eight changed", random_line_string(&base),
                          random_line_string(&document), &arenas.arena);
    test_arenas_destroy(&arenas);
}

static void test_pathological_prefix_line() {
    TestArenas arenas = test_arenas_create();
    RandomLine line = random_line_create(DIFF_INTRALINE_SIZE_LIMIT, &arenas.scratch);
    random_line_append_repeated(&line, string_literal("value = compute(first, second) + 1; "), DIFF_INTRALINE_SIZE_LIMIT);
    String whole = random_line_string(&line);
    IntralineDiff diff = {};
    const uint32_t prefix_sizes[] = {0, 1, 5, 6, 8000, (uint32_t)whole.size - 1};
    for (uint32_t prefix_size : prefix_sizes) {
        String prefix = {line.bytes, prefix_size};
        ByteRange rest = {prefix_size, (uint32_t)whole.size};
        CHECK(intraline_run(prefix, whole, &arenas.arena, &arenas.scratch, &diff));
        // Cut inside the word "value" the prefix ends with another word than the line has there,
        // and the lines have too little in common.
        CHECK(diff_equals(&diff, nullptr, 0, &rest, 1) || prefix_size == 1);
        CHECK(intraline_run(whole, prefix, &arenas.arena, &arenas.scratch, &diff));
        CHECK(diff_equals(&diff, &rest, 1, nullptr, 0) || prefix_size == 1);
        arena_rewind(&arenas.arena, 0);
    }
    String half = {line.bytes, 8000};
    intraline_report_time("a 16 KB line against its first 8000 bytes", whole, half, &arenas.arena);
    test_arenas_destroy(&arenas);
}

static void test_typical_lines_time() {
    TestArenas arenas = test_arenas_create();
    const String pairs[][2] = {
        {string_literal("    uint32_t count = document_line_count(document, first_line, line_count) + trailing_count;"),
         string_literal(
             "    uint32_t item_count = document_line_count(document, first_line, line_count) + trailing_count;")},
        {string_literal("        if (offset < text.size && text.data[offset] == '\\n') return offset + 1; // newline"),
         string_literal(
             "        if (offset < text.size && text.data[offset] == '\\r') return offset + 2; // carriage return")},
        {string_literal("static bool view_move_caret(View *view, const Document *document, uint64_t offset) {"),
         string_literal(
             "static bool view_move_caret(View *view, const Document *document, uint64_t offset, bool extends) {")},
        {string_literal("    for (uint32_t index = 0; index < array->count; index += 1) total += array->items[index].size;"),
         string_literal(
             "        for (uint64_t index = first; index < array->count; index += 2) total += array->items[index].size;")},
        {string_literal("const char *message = \"The quick brown fox jumps over the lazy dog and keeps on running\";"),
         string_literal("const char *message = \"The quick red fox jumped over the lazy dogs and kept on running\";")},
        {string_literal("    result->status = Status::Ok; result->value = compute_value(input, options, &scratch);"),
         string_literal("    return render_frame(window, draw_list, glyph_atlas, frame_arena, time_now_nanoseconds());")},
    };
    uint64_t total_nanoseconds = 0;
    uint64_t total_thread_nanoseconds = 0;
    uint64_t pair_count = sizeof(pairs) / sizeof(pairs[0]);
    for (const String *pair : pairs) {
        IntralineDiff diff = {};
        CHECK(intraline_run(pair[0], pair[1], &arenas.arena, &arenas.scratch, &diff));
        arena_rewind(&arenas.arena, 0);
        TestTimes times = intraline_measure(pair[0], pair[1], &arenas.arena);
        total_nanoseconds += times.clock_nanoseconds;
        total_thread_nanoseconds += times.thread_nanoseconds;
    }
    printf("diff_intraline, typical lines of about 100 bytes: %llu ns on average\n",
           (unsigned long long)(total_nanoseconds / pair_count));
    CHECK(memory_is_guarded() || total_thread_nanoseconds / pair_count < INTRALINE_TIME_BOUND_NANOSECONDS);
    test_arenas_destroy(&arenas);
}

int32_t main() {
    test_tokens_table();
    test_tokens_against_model();
    test_identical_and_empty_lines();
    test_table();
    test_random_pairs();
    test_random_long_pairs();
    test_arena_full();
    test_work_limit();
    test_lines_above_size_limit();
    test_arena_need();
    test_pathological_repeated_character();
    test_pathological_random_lines();
    test_pathological_alternating_tokens();
    test_pathological_multi_byte_lines();
    test_pathological_prefix_line();
    test_typical_lines_time();
    return test_finish("diff_intraline");
}
