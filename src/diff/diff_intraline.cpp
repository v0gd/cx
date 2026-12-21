#include "diff/diff.h"
#include "diff/diff_intraline_tokens.h"

enum struct DiffIntralineByteClass : uint8_t {
    Other,
    Word,
    Digit,
    Whitespace,
};

struct DiffIntralineByteClasses {
    DiffIntralineByteClass classes[256];
};

static constexpr DiffIntralineByteClasses diff_intraline_byte_classes_make() {
    DiffIntralineByteClasses table = {};
    for (uint32_t byte = 0; byte < 256; byte += 1) {
        DiffIntralineByteClass byte_class = DiffIntralineByteClass::Other;
        if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || byte == '_' || byte >= 0x80) {
            byte_class = DiffIntralineByteClass::Word;
        } else if (byte >= '0' && byte <= '9') {
            byte_class = DiffIntralineByteClass::Digit;
        } else if (byte == ' ' || byte == '\t') {
            byte_class = DiffIntralineByteClass::Whitespace;
        }
        table.classes[byte] = byte_class;
    }
    return table;
}

static constexpr DiffIntralineByteClasses DIFF_INTRALINE_BYTE_CLASSES = diff_intraline_byte_classes_make();

static DiffIntralineByteClass diff_intraline_byte_class(uint8_t byte) {
    return DIFF_INTRALINE_BYTE_CLASSES.classes[byte];
}

uint32_t diff_intraline_token_end(String line, uint32_t start_offset, DiffIntralineTokenKind *kind) {
    ASSERT(start_offset < line.size);
    uint32_t end_offset = start_offset + 1;
    switch (diff_intraline_byte_class(line.data[start_offset])) {
    case DiffIntralineByteClass::Word:
        *kind = DiffIntralineTokenKind::Word;
        while (end_offset < line.size) {
            DiffIntralineByteClass byte_class = diff_intraline_byte_class(line.data[end_offset]);
            if (byte_class != DiffIntralineByteClass::Word && byte_class != DiffIntralineByteClass::Digit) break;
            end_offset += 1;
        }
        break;
    case DiffIntralineByteClass::Digit:
        *kind = DiffIntralineTokenKind::Number;
        while (end_offset < line.size && diff_intraline_byte_class(line.data[end_offset]) == DiffIntralineByteClass::Digit) {
            end_offset += 1;
        }
        break;
    case DiffIntralineByteClass::Whitespace:
        *kind = DiffIntralineTokenKind::Whitespace;
        while (end_offset < line.size &&
               diff_intraline_byte_class(line.data[end_offset]) == DiffIntralineByteClass::Whitespace) {
            end_offset += 1;
        }
        break;
    case DiffIntralineByteClass::Other:
        *kind = DiffIntralineTokenKind::Other;
        break;
    }
    return end_offset;
}

// True when a range that started or ended at `offset` would split a UTF-8 sequence of `text`.
static bool diff_intraline_is_inside_sequence(String text, uint32_t offset) {
    if (offset == 0 || offset >= text.size) return false;
    return (text.data[offset] & 0xC0) == 0x80 && text.data[offset - 1] >= 0x80;
}

// The size of the longest common prefix of the two texts and of the longest common suffix of what
// follows it, each shortened until it splits a UTF-8 sequence in neither text.
static void diff_intraline_common_sizes(String base, String document, uint32_t *common_prefix_size,
                                        uint32_t *common_suffix_size) {
    uint32_t shorter_size = (uint32_t)minimum(base.size, document.size);
    uint32_t prefix_size = 0;
    while (shorter_size - prefix_size >= 8) {
        uint64_t base_word;
        uint64_t document_word;
        memcpy(&base_word, base.data + prefix_size, 8);
        memcpy(&document_word, document.data + prefix_size, 8);
        if (base_word != document_word) {
            // Little-endian: the lowest differing bit belongs to the first differing byte.
            prefix_size += (uint32_t)__builtin_ctzll(base_word ^ document_word) / 8;
            break;
        }
        prefix_size += 8;
    }
    while (prefix_size < shorter_size && base.data[prefix_size] == document.data[prefix_size]) prefix_size += 1;
    while (diff_intraline_is_inside_sequence(base, prefix_size) || diff_intraline_is_inside_sequence(document, prefix_size)) {
        prefix_size -= 1;
    }

    uint32_t suffix_size_limit = shorter_size - prefix_size;
    uint32_t suffix_size = 0;
    while (suffix_size_limit - suffix_size >= 8) {
        uint64_t base_word;
        uint64_t document_word;
        memcpy(&base_word, base.data + base.size - suffix_size - 8, 8);
        memcpy(&document_word, document.data + document.size - suffix_size - 8, 8);
        if (base_word != document_word) {
            suffix_size += (uint32_t)__builtin_clzll(base_word ^ document_word) / 8;
            break;
        }
        suffix_size += 8;
    }
    while (suffix_size < suffix_size_limit &&
           base.data[base.size - suffix_size - 1] == document.data[document.size - suffix_size - 1]) {
        suffix_size += 1;
    }
    while (suffix_size > 0 && (diff_intraline_is_inside_sequence(base, (uint32_t)base.size - suffix_size) ||
                               diff_intraline_is_inside_sequence(document, (uint32_t)document.size - suffix_size))) {
        suffix_size -= 1;
    }
    *common_prefix_size = prefix_size;
    *common_suffix_size = suffix_size;
}

struct DiffIntralineTokens {
    uint32_t *offsets;   // token_count + 1 offsets into the line
    uint32_t *ids;       // equal for equal tokens of either line
    bool *is_changed;
    uint32_t token_count;
    uint32_t long_token_count;   // tokens of more than one byte
};

// Cuts bytes [start_offset, end_offset) of `line`, which start and end at token boundaries, into tokens.
static bool diff_intraline_tokens_create(DiffIntralineTokens *tokens, String line, uint32_t start_offset,
                                         uint32_t end_offset, Arena *arena) {
    *tokens = {};
    uint32_t size = end_offset - start_offset;
    tokens->offsets = arena_allocate_array<uint32_t>(arena, (uint64_t)size + 1);
    tokens->ids = arena_allocate_array<uint32_t>(arena, size);
    tokens->is_changed = arena_allocate_array<bool>(arena, size);
    if (tokens->offsets == nullptr || tokens->ids == nullptr || tokens->is_changed == nullptr) return false;
    String cut_line = {line.data, end_offset};
    uint32_t offset = start_offset;
    while (offset < end_offset) {
        DiffIntralineTokenKind kind = DiffIntralineTokenKind::Other;
        tokens->offsets[tokens->token_count] = offset;
        tokens->token_count += 1;
        uint32_t token_end_offset = diff_intraline_token_end(cut_line, offset, &kind);
        if (token_end_offset - offset > 1) tokens->long_token_count += 1;
        offset = token_end_offset;
    }
    tokens->offsets[tokens->token_count] = end_offset;
    return true;
}

struct DiffIntralineInternedToken {
    const uint8_t *data;
    uint32_t size;
    uint32_t hash;
};

// Gives equal tokens of both lines equal ids: a single byte is its own id, longer tokens are numbered from 256.
struct DiffIntralineInterner {
    DiffIntralineInternedToken *interned_tokens;
    uint32_t interned_token_count;
    uint32_t *slots;   // index into interned_tokens + 1; 0 marks a free slot
    uint32_t slot_mask;
};

// A token that meets this many occupied slots gets an id of its own, which keeps interning linear
// whatever the hashes are; the comparison then sees it as a token that occurs once.
constexpr uint32_t DIFF_INTRALINE_PROBE_LIMIT = 16;

static bool diff_intraline_interner_create(DiffIntralineInterner *interner, uint32_t token_limit, Arena *arena) {
    *interner = {};
    uint32_t slot_count = 16;
    while (slot_count < 2 * token_limit) slot_count *= 2;
    interner->interned_tokens = arena_allocate_array<DiffIntralineInternedToken>(arena, token_limit);
    interner->slots = arena_allocate_array<uint32_t>(arena, slot_count);
    interner->slot_mask = slot_count - 1;
    return interner->interned_tokens != nullptr && interner->slots != nullptr;
}

static uint32_t diff_intraline_interner_add(DiffIntralineInterner *interner, const uint8_t *data, uint32_t size) {
    if (size == 1) return data[0];
    uint32_t hash = (uint32_t)hash_bytes(data, size);
    uint32_t slot = hash & interner->slot_mask;
    uint32_t free_slot = INVALID_INDEX;
    for (uint32_t probe = 0; probe < DIFF_INTRALINE_PROBE_LIMIT; probe += 1) {
        uint32_t stored = interner->slots[slot];
        if (stored == 0) {
            free_slot = slot;
            break;
        }
        const DiffIntralineInternedToken *candidate = &interner->interned_tokens[stored - 1];
        if (candidate->hash == hash && candidate->size == size && memcmp(candidate->data, data, size) == 0) {
            return 256 + stored - 1;
        }
        slot = (slot + 1) & interner->slot_mask;
    }
    uint32_t index = interner->interned_token_count;
    interner->interned_tokens[index] = {data, size, hash};
    interner->interned_token_count += 1;
    if (free_slot != INVALID_INDEX) interner->slots[free_slot] = index + 1;
    return 256 + index;
}

static void diff_intraline_tokens_intern(DiffIntralineTokens *tokens, String line, DiffIntralineInterner *interner) {
    for (uint32_t index = 0; index < tokens->token_count; index += 1) {
        uint32_t offset = tokens->offsets[index];
        tokens->ids[index] = diff_intraline_interner_add(interner, line.data + offset, tokens->offsets[index + 1] - offset);
    }
}

static_assert(2 * DIFF_INTRALINE_SIZE_LIMIT <= UINT16_MAX, "furthest positions are stored as uint16_t");

enum struct DiffIntralineResult : uint8_t {
    Done,
    WorkLimitReached,
    ArenaFull,
};

// The diagonals a round of `edit_count` edits can reach inside the grid; every second one is visited.
static int32_t diff_intraline_first_diagonal(int32_t edit_count, int32_t document_count) {
    return -edit_count + 2 * maximum(0, edit_count - document_count);
}

static int32_t diff_intraline_last_diagonal(int32_t edit_count, int32_t base_count) {
    return edit_count - 2 * maximum(0, edit_count - base_count);
}

// Finds a shortest edit script between the two id sequences (Myers' greedy algorithm) and sets
// is_changed for every token it removes or inserts. Both sequences hold at least one token.
// Work is one unit per diagonal visited and per pair of equal tokens stepped over.
static DiffIntralineResult diff_intraline_tokens_compare(DiffIntralineTokens *base, DiffIntralineTokens *document,
                                                         Arena *arena) {
    int32_t base_count = (int32_t)base->token_count;
    int32_t document_count = (int32_t)document->token_count;
    int32_t edit_limit = base_count + document_count;
    uint64_t trace_capacity =
        minimum<uint64_t>(DIFF_INTRALINE_WORK_LIMIT, ((uint64_t)edit_limit + 1) * ((uint64_t)edit_limit + 2) / 2);
    // furthest[diagonal + document_count + 1] is the largest base index reached on a diagonal, where
    // diagonal = base index - document index. A round reads the diagonals next to those it visits.
    uint16_t *furthest = arena_allocate_array<uint16_t>(arena, (uint64_t)edit_limit + 3);
    uint16_t *trace = arena_allocate_array<uint16_t>(arena, trace_capacity);
    if (furthest == nullptr || trace == nullptr) return DiffIntralineResult::ArenaFull;
    uint16_t *furthest_origin = furthest + document_count + 1;

    uint64_t work = 0;
    uint64_t trace_count = 0;
    int32_t edit_count = 0;
    bool is_end_reached = false;
    while (!is_end_reached) {
        int32_t first_diagonal = diff_intraline_first_diagonal(edit_count, document_count);
        int32_t last_diagonal = diff_intraline_last_diagonal(edit_count, base_count);
        uint64_t round_size = (uint64_t)(last_diagonal - first_diagonal) / 2 + 1;
        if (work + round_size > DIFF_INTRALINE_WORK_LIMIT) return DiffIntralineResult::WorkLimitReached;
        work += round_size;
        for (int32_t diagonal = first_diagonal; diagonal <= last_diagonal; diagonal += 2) {
            int32_t base_index = 0;
            if (edit_count > 0) {
                bool is_insertion = diagonal == -edit_count ||
                                    (diagonal != edit_count && furthest_origin[diagonal - 1] < furthest_origin[diagonal + 1]);
                base_index = is_insertion ? furthest_origin[diagonal + 1] : furthest_origin[diagonal - 1] + 1;
            }
            int32_t document_index = base_index - diagonal;
            while (base_index < base_count && document_index < document_count &&
                   base->ids[base_index] == document->ids[document_index]) {
                base_index += 1;
                document_index += 1;
                work += 1;
            }
            furthest_origin[diagonal] = (uint16_t)base_index;
            trace[trace_count] = (uint16_t)base_index;
            trace_count += 1;
            if (base_index >= base_count && document_index >= document_count) {
                is_end_reached = true;
                break;
            }
            if (work > DIFF_INTRALINE_WORK_LIMIT) return DiffIntralineResult::WorkLimitReached;
        }
        if (!is_end_reached) edit_count += 1;
    }

    // Walk back from the end through the rounds: each round's positions are in `trace`, the last
    // round's only up to the diagonal that reached the end.
    int32_t diagonal = base_count - document_count;
    uint64_t round_start = trace_count - ((uint64_t)(diagonal - diff_intraline_first_diagonal(edit_count, document_count)) / 2 + 1);
    while (edit_count > 0) {
        int32_t previous_first_diagonal = diff_intraline_first_diagonal(edit_count - 1, document_count);
        int32_t previous_last_diagonal = diff_intraline_last_diagonal(edit_count - 1, base_count);
        uint64_t previous_round_start = round_start - ((uint64_t)(previous_last_diagonal - previous_first_diagonal) / 2 + 1);
        const uint16_t *previous_round = trace + previous_round_start;
        bool is_insertion = diagonal == -edit_count;
        if (!is_insertion && diagonal != edit_count) {
            is_insertion = previous_round[(diagonal - 1 - previous_first_diagonal) / 2] <
                           previous_round[(diagonal + 1 - previous_first_diagonal) / 2];
        }
        int32_t previous_diagonal = is_insertion ? diagonal + 1 : diagonal - 1;
        int32_t previous_base_index = previous_round[(previous_diagonal - previous_first_diagonal) / 2];
        int32_t previous_document_index = previous_base_index - previous_diagonal;
        if (is_insertion) {
            ASSERT(previous_document_index >= 0 && previous_document_index < document_count);
            document->is_changed[previous_document_index] = true;
        } else {
            ASSERT(previous_base_index < base_count);
            base->is_changed[previous_base_index] = true;
        }
        diagonal = previous_diagonal;
        round_start = previous_round_start;
        edit_count -= 1;
    }
    return DiffIntralineResult::Done;
}

static bool diff_intraline_is_word_or_digit(DiffIntralineByteClass byte_class) {
    return byte_class == DiffIntralineByteClass::Word || byte_class == DiffIntralineByteClass::Digit;
}

// True when a token cannot end between two bytes of these classes, wherever they stand in a line.
// (A digit followed by a word byte may still be the end of a number.)
static bool diff_intraline_classes_may_join(DiffIntralineByteClass first, DiffIntralineByteClass second) {
    if (first == DiffIntralineByteClass::Whitespace) return second == DiffIntralineByteClass::Whitespace;
    return diff_intraline_is_word_or_digit(first) && diff_intraline_is_word_or_digit(second);
}

// The largest offset up to `offset` where a token starts whatever the bytes from `offset` on are.
static uint32_t diff_intraline_token_start_before(String line, uint32_t offset) {
    if (offset == 0 || diff_intraline_byte_class(line.data[offset - 1]) == DiffIntralineByteClass::Other) return offset;
    offset -= 1;
    while (offset > 0 && diff_intraline_classes_may_join(diff_intraline_byte_class(line.data[offset - 1]),
                                                         diff_intraline_byte_class(line.data[offset]))) {
        offset -= 1;
    }
    return offset;
}

// The part of a common suffix of `suffix_size` bytes that starts where a token starts in both lines.
static uint32_t diff_intraline_token_suffix_size(String base, String document, uint32_t suffix_size) {
    if (suffix_size == 0) return 0;
    const uint8_t *suffix = base.data + base.size - suffix_size;
    DiffIntralineByteClass first_class = diff_intraline_byte_class(suffix[0]);
    bool is_token_start = true;
    if (base.size > suffix_size) {
        DiffIntralineByteClass before = diff_intraline_byte_class(base.data[base.size - suffix_size - 1]);
        is_token_start = is_token_start && !diff_intraline_classes_may_join(before, first_class);
    }
    if (document.size > suffix_size) {
        DiffIntralineByteClass before = diff_intraline_byte_class(document.data[document.size - suffix_size - 1]);
        is_token_start = is_token_start && !diff_intraline_classes_may_join(before, first_class);
    }
    if (is_token_start) return suffix_size;
    uint32_t skipped_size = 1;
    while (skipped_size < suffix_size && diff_intraline_classes_may_join(diff_intraline_byte_class(suffix[skipped_size - 1]),
                                                                         diff_intraline_byte_class(suffix[skipped_size]))) {
        skipped_size += 1;
    }
    return suffix_size - skipped_size;
}

// Code points, counted as the places where a range may start.
static uint32_t diff_intraline_code_point_count(String text) {
    uint32_t count = 0;
    for (uint32_t offset = 0; offset < text.size; offset += 1) {
        if (!diff_intraline_is_inside_sequence(text, offset)) count += 1;
    }
    return count;
}

// The sizes of the common prefix and suffix that a token replaced by another token of its kind
// keeps unmarked. A word keeps them only when they hold at least half the code points of the
// shorter word; a whitespace run always does.
static void diff_intraline_narrow_token(String base_token, String document_token, uint32_t *prefix_size, uint32_t *suffix_size) {
    diff_intraline_common_sizes(base_token, document_token, prefix_size, suffix_size);
    if (diff_intraline_byte_class(base_token.data[0]) == DiffIntralineByteClass::Whitespace) return;
    uint32_t common_count = diff_intraline_code_point_count({base_token.data, *prefix_size}) +
                            diff_intraline_code_point_count({base_token.data + base_token.size - *suffix_size, *suffix_size});
    uint32_t shorter_count =
        minimum(diff_intraline_code_point_count(base_token), diff_intraline_code_point_count(document_token));
    if (2 * common_count < shorter_count) {
        *prefix_size = 0;
        *suffix_size = 0;
    }
}

static void diff_intraline_append_range(ByteRange *ranges, uint32_t *range_count, uint32_t start_offset, uint32_t end_offset) {
    if (start_offset == end_offset) return;
    ranges[*range_count] = {start_offset, end_offset};
    *range_count += 1;
}

// Compares what the lines hold between their first `start_offset` and their last `suffix_size`
// bytes, which are equal and end and start between tokens, token by token. Appends the ranges; a
// line gets at most one per two bytes compared, plus one.
static DiffIntralineResult diff_intraline_compare_lines(String base_line, String document_line, uint32_t start_offset,
                                                  uint32_t suffix_size, Arena *arena, ByteRange *base_ranges,
                                                  uint32_t *base_range_count, ByteRange *document_ranges,
                                                  uint32_t *document_range_count) {
    DiffIntralineTokens base = {};
    DiffIntralineTokens document = {};
    if (!diff_intraline_tokens_create(&base, base_line, start_offset, (uint32_t)base_line.size - suffix_size, arena) ||
        !diff_intraline_tokens_create(&document, document_line, start_offset, (uint32_t)document_line.size - suffix_size,
                                      arena)) {
        return DiffIntralineResult::ArenaFull;
    }
    DiffIntralineInterner interner = {};
    if (!diff_intraline_interner_create(&interner, base.long_token_count + document.long_token_count, arena)) {
        return DiffIntralineResult::ArenaFull;
    }
    diff_intraline_tokens_intern(&base, base_line, &interner);
    diff_intraline_tokens_intern(&document, document_line, &interner);

    uint32_t equal_start_count = 0;
    uint32_t shorter_count = minimum(base.token_count, document.token_count);
    while (equal_start_count < shorter_count && base.ids[equal_start_count] == document.ids[equal_start_count]) {
        equal_start_count += 1;
    }
    uint32_t equal_end_count = 0;
    while (equal_end_count < shorter_count - equal_start_count &&
           base.ids[base.token_count - equal_end_count - 1] == document.ids[document.token_count - equal_end_count - 1]) {
        equal_end_count += 1;
    }
    DiffIntralineTokens base_middle = {};
    base_middle.ids = base.ids + equal_start_count;
    base_middle.is_changed = base.is_changed + equal_start_count;
    base_middle.token_count = base.token_count - equal_start_count - equal_end_count;
    DiffIntralineTokens document_middle = {};
    document_middle.ids = document.ids + equal_start_count;
    document_middle.is_changed = document.is_changed + equal_start_count;
    document_middle.token_count = document.token_count - equal_start_count - equal_end_count;
    if (base_middle.token_count == 0 || document_middle.token_count == 0) {
        for (uint32_t index = 0; index < base_middle.token_count; index += 1) base_middle.is_changed[index] = true;
        for (uint32_t index = 0; index < document_middle.token_count; index += 1) document_middle.is_changed[index] = true;
    } else {
        DiffIntralineResult result = diff_intraline_tokens_compare(&base_middle, &document_middle, arena);
        if (result != DiffIntralineResult::Done) return result;
    }

    uint32_t base_index = 0;
    uint32_t document_index = 0;
    while (base_index < base.token_count || document_index < document.token_count) {
        if (base_index < base.token_count && document_index < document.token_count && !base.is_changed[base_index] &&
            !document.is_changed[document_index]) {
            base_index += 1;
            document_index += 1;
            continue;
        }
        uint32_t base_first = base_index;
        uint32_t document_first = document_index;
        while (base_index < base.token_count && base.is_changed[base_index]) base_index += 1;
        while (document_index < document.token_count && document.is_changed[document_index]) document_index += 1;
        ASSERT(base_index > base_first || document_index > document_first);

        uint32_t base_start_offset = base.offsets[base_first];
        uint32_t base_end_offset = base.offsets[base_index];
        uint32_t document_start_offset = document.offsets[document_first];
        uint32_t document_end_offset = document.offsets[document_index];
        if (base_index - base_first == 1 && document_index - document_first == 1) {
            DiffIntralineByteClass base_class = diff_intraline_byte_class(base_line.data[base_start_offset]);
            DiffIntralineByteClass document_class = diff_intraline_byte_class(document_line.data[document_start_offset]);
            if (base_class == document_class &&
                (base_class == DiffIntralineByteClass::Word || base_class == DiffIntralineByteClass::Whitespace)) {
                uint32_t kept_prefix_size = 0;
                uint32_t kept_suffix_size = 0;
                diff_intraline_narrow_token({base_line.data + base_start_offset, base_end_offset - base_start_offset},
                                      {document_line.data + document_start_offset, document_end_offset - document_start_offset},
                                      &kept_prefix_size, &kept_suffix_size);
                base_start_offset += kept_prefix_size;
                base_end_offset -= kept_suffix_size;
                document_start_offset += kept_prefix_size;
                document_end_offset -= kept_suffix_size;
            }
        }
        diff_intraline_append_range(base_ranges, base_range_count, base_start_offset, base_end_offset);
        diff_intraline_append_range(document_ranges, document_range_count, document_start_offset, document_end_offset);
    }
    return DiffIntralineResult::Done;
}

// Code points other than spaces and tab characters in a part of `line` that splits no UTF-8 sequence.
static uint32_t diff_intraline_visible_count(String line, uint32_t start_offset, uint32_t end_offset) {
    uint32_t count = 0;
    uint8_t previous = 0;
    for (uint32_t offset = start_offset; offset < end_offset; offset += 1) {
        uint8_t byte = line.data[offset];
        bool is_whitespace = byte == ' ' || byte == '\t';
        bool is_inside_sequence = (byte & 0xC0) == 0x80 && previous >= 0x80;
        count += !is_whitespace && !is_inside_sequence ? 1 : 0;
        previous = byte;
    }
    return count;
}

bool diff_intraline(String base_line, String document_line, Arena *arena, IntralineDiff *diff) {
    *diff = {};
    bool is_compared = base_line.size <= DIFF_INTRALINE_SIZE_LIMIT && document_line.size <= DIFF_INTRALINE_SIZE_LIMIT;
    if (!is_compared) {
        base_line.size = minimum<uint64_t>(base_line.size, UINT32_MAX);
        document_line.size = minimum<uint64_t>(document_line.size, UINT32_MAX);
    }
    uint32_t base_size = (uint32_t)base_line.size;
    uint32_t document_size = (uint32_t)document_line.size;
    uint32_t prefix_size = 0;
    uint32_t suffix_size = 0;
    if (is_compared) diff_intraline_common_sizes(base_line, document_line, &prefix_size, &suffix_size);
    uint32_t base_middle_size = base_size - prefix_size - suffix_size;
    uint32_t document_middle_size = document_size - prefix_size - suffix_size;
    if (is_compared && base_middle_size == 0 && document_middle_size == 0) return true;

    // Tokens that reach into the common prefix or suffix differ as a whole.
    uint32_t token_start_offset = diff_intraline_token_start_before(base_line, prefix_size);
    uint32_t token_suffix_size = is_compared ? diff_intraline_token_suffix_size(base_line, document_line, suffix_size) : 0;
    // A range is at least one byte and is followed by at least one byte outside of it; a line that
    // ends up as a single range needs room for one.
    uint32_t base_range_capacity = (base_size - token_start_offset - token_suffix_size) / 2 + 1;
    uint32_t document_range_capacity = (document_size - token_start_offset - token_suffix_size) / 2 + 1;
    if (!is_compared) {
        base_range_capacity = 1;
        document_range_capacity = 1;
    }
    uint64_t arena_mark = arena->used_size;
    ByteRange *base_ranges = arena_allocate_array<ByteRange>(arena, (uint64_t)base_range_capacity + document_range_capacity);
    if (base_ranges == nullptr) return false;
    ByteRange *document_ranges = base_ranges + base_range_capacity;
    uint64_t ranges_end_mark = arena->used_size;
    uint32_t base_range_count = 0;
    uint32_t document_range_count = 0;

    bool is_whole = !is_compared;
    if (is_compared) {
        DiffIntralineResult result =
            diff_intraline_compare_lines(base_line, document_line, token_start_offset, token_suffix_size, arena, base_ranges,
                                   &base_range_count, document_ranges, &document_range_count);
        arena_rewind(arena, ranges_end_mark);
        if (result == DiffIntralineResult::ArenaFull) {
            arena_rewind(arena, arena_mark);
            return false;
        }
        if (result == DiffIntralineResult::WorkLimitReached) {
            base_range_count = 0;
            document_range_count = 0;
            diff_intraline_append_range(base_ranges, &base_range_count, prefix_size, base_size - suffix_size);
            diff_intraline_append_range(document_ranges, &document_range_count, prefix_size, document_size - suffix_size);
        }
        uint32_t base_visible_count = diff_intraline_visible_count(base_line, 0, base_size);
        uint32_t kept_visible_count = base_visible_count;
        for (uint32_t index = 0; index < base_range_count; index += 1) {
            kept_visible_count -=
                diff_intraline_visible_count(base_line, base_ranges[index].start_offset, base_ranges[index].end_offset);
        }
        uint32_t shorter_visible_count =
            minimum(base_visible_count, diff_intraline_visible_count(document_line, 0, document_size));
        is_whole = 2 * kept_visible_count < shorter_visible_count;
    }
    if (is_whole) {
        base_range_count = 0;
        document_range_count = 0;
        diff_intraline_append_range(base_ranges, &base_range_count, 0, base_size);
        diff_intraline_append_range(document_ranges, &document_range_count, 0, document_size);
    }

    memmove(base_ranges + base_range_count, document_ranges, document_range_count * sizeof(ByteRange));
    document_ranges = base_ranges + base_range_count;
    uint32_t unused_range_count = base_range_capacity + document_range_capacity - base_range_count - document_range_count;
    // Gives the unused end of the block back: the arena keeps exactly the ranges.
    arena_rewind(arena, base_range_count + document_range_count == 0 ? arena_mark
                                                                     : ranges_end_mark - unused_range_count * sizeof(ByteRange));
    if (base_range_count > 0) diff->base_ranges = base_ranges;
    diff->base_range_count = base_range_count;
    if (document_range_count > 0) diff->document_ranges = document_ranges;
    diff->document_range_count = document_range_count;
    return true;
}
