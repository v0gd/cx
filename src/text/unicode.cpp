#include "text/unicode.h"

#include "text/unicode_record.h"
#include "text/utf8.h"

#include "text/unicode_tables.inc"

// WAVING BLACK FLAG: the tag characters behind it spell the region of a flag.
constexpr uint32_t FLAG_BASE = 0x1F3F4;
constexpr uint32_t EMOJI_VARIATION_SELECTOR = 0xFE0F;

// What the code points of a Text cluster so far allow to follow, by the rules of UAX #29.
enum struct ClusterState : uint8_t {
    End,                  // the code point looked at starts the next cluster
    Plain,                // GB9, GB9a: only code points that continue every cluster
    Prepend,              // GB9b: after Prepend; a cluster also starts in this state
    HangulL,              // GB6: after L
    HangulV,              // GB7: after V or LV
    HangulT,              // GB8: after T or LVT
    RegionalIndicator,    // GB12, GB13: after the first regional indicator of a pair
    Pictographic,         // GB11: after Extended_Pictographic Extend*
    PictographicJoiner,   // GB11: after Extended_Pictographic Extend* ZWJ
    Consonant,            // GB9c: after Consonant and code points with Indic_Conjunct_Break=Extend
    ConsonantLinker,      // GB9c: the same with at least one Linker among them
    Count,
};

struct ClusterTransition {
    ClusterState state;
    BreakClass break_class;
    ClusterState next_state;
};

// The transitions that keep a code point in the cluster. GB9 and GB9a come on top of them: Extend,
// ZWJ and SpacingMark continue a cluster in every state, and lead to Plain where nothing here says
// otherwise.
constexpr ClusterTransition CLUSTER_TRANSITIONS[] = {
    {ClusterState::Prepend, BreakClass::Other, ClusterState::Plain},
    {ClusterState::Prepend, BreakClass::Prepend, ClusterState::Prepend},
    {ClusterState::Prepend, BreakClass::HangulL, ClusterState::HangulL},
    {ClusterState::Prepend, BreakClass::HangulV, ClusterState::HangulV},
    {ClusterState::Prepend, BreakClass::HangulLV, ClusterState::HangulV},
    {ClusterState::Prepend, BreakClass::HangulT, ClusterState::HangulT},
    {ClusterState::Prepend, BreakClass::HangulLVT, ClusterState::HangulT},
    {ClusterState::Prepend, BreakClass::RegionalIndicator, ClusterState::RegionalIndicator},
    {ClusterState::Prepend, BreakClass::ExtendedPictographic, ClusterState::Pictographic},
    {ClusterState::Prepend, BreakClass::Consonant, ClusterState::Consonant},

    {ClusterState::HangulL, BreakClass::HangulL, ClusterState::HangulL},
    {ClusterState::HangulL, BreakClass::HangulV, ClusterState::HangulV},
    {ClusterState::HangulL, BreakClass::HangulLV, ClusterState::HangulV},
    {ClusterState::HangulL, BreakClass::HangulLVT, ClusterState::HangulT},
    {ClusterState::HangulV, BreakClass::HangulV, ClusterState::HangulV},
    {ClusterState::HangulV, BreakClass::HangulT, ClusterState::HangulT},
    {ClusterState::HangulT, BreakClass::HangulT, ClusterState::HangulT},

    {ClusterState::RegionalIndicator, BreakClass::RegionalIndicator, ClusterState::Plain},

    {ClusterState::Pictographic, BreakClass::Extend, ClusterState::Pictographic},
    {ClusterState::Pictographic, BreakClass::ExtendOutsideConjunct, ClusterState::Pictographic},
    {ClusterState::Pictographic, BreakClass::Linker, ClusterState::Pictographic},
    {ClusterState::Pictographic, BreakClass::ZeroWidthJoiner, ClusterState::PictographicJoiner},
    {ClusterState::PictographicJoiner, BreakClass::ExtendedPictographic, ClusterState::Pictographic},

    {ClusterState::Consonant, BreakClass::Extend, ClusterState::Consonant},
    {ClusterState::Consonant, BreakClass::ZeroWidthJoiner, ClusterState::Consonant},
    {ClusterState::Consonant, BreakClass::Linker, ClusterState::ConsonantLinker},
    {ClusterState::ConsonantLinker, BreakClass::Extend, ClusterState::ConsonantLinker},
    {ClusterState::ConsonantLinker, BreakClass::ZeroWidthJoiner, ClusterState::ConsonantLinker},
    {ClusterState::ConsonantLinker, BreakClass::Linker, ClusterState::ConsonantLinker},
    {ClusterState::ConsonantLinker, BreakClass::Consonant, ClusterState::Consonant},
};

struct ClusterStateTable {
    ClusterState next[(uint32_t)ClusterState::Count][(uint32_t)BreakClass::Count];
};

static constexpr ClusterStateTable cluster_state_table_make() {
    constexpr BreakClass CONTINUING_CLASSES[] = {BreakClass::Extend, BreakClass::ExtendOutsideConjunct,
                                                 BreakClass::Linker, BreakClass::ZeroWidthJoiner,
                                                 BreakClass::SpacingMark};
    ClusterStateTable table = {};
    for (uint32_t state = (uint32_t)ClusterState::Plain; state < (uint32_t)ClusterState::Count; state += 1) {
        for (uint32_t index = 0; index < sizeof(CONTINUING_CLASSES) / sizeof(BreakClass); index += 1) {
            table.next[state][(uint32_t)CONTINUING_CLASSES[index]] = ClusterState::Plain;
        }
    }
    for (uint32_t index = 0; index < sizeof(CLUSTER_TRANSITIONS) / sizeof(ClusterTransition); index += 1) {
        ClusterTransition transition = CLUSTER_TRANSITIONS[index];
        table.next[(uint32_t)transition.state][(uint32_t)transition.break_class] = transition.next_state;
    }
    return table;
}

constexpr ClusterStateTable CLUSTER_STATE_TABLE = cluster_state_table_make();

static ClusterState cluster_state_next(ClusterState state, uint32_t record) {
    return CLUSTER_STATE_TABLE.next[(uint32_t)state][record & RECORD_BREAK_CLASS_MASK];
}

// For every BreakClass, one bit per BreakClass that can follow it inside a cluster in at least one
// state. Two neighbouring code points whose pair is missing here are never in the same cluster.
struct BreakClassFollowers {
    uint16_t masks[(uint32_t)BreakClass::Count];
};

static constexpr BreakClassFollowers break_class_followers_make(const ClusterStateTable *table) {
    BreakClassFollowers followers = {};
    for (uint32_t state = 0; state < (uint32_t)ClusterState::Count; state += 1) {
        for (uint32_t break_class = 0; break_class < (uint32_t)BreakClass::Count; break_class += 1) {
            ClusterState state_behind = table->next[state][break_class];
            if (state_behind == ClusterState::End) continue;
            for (uint32_t follower = 0; follower < (uint32_t)BreakClass::Count; follower += 1) {
                if (table->next[(uint32_t)state_behind][follower] != ClusterState::End) {
                    followers.masks[break_class] = (uint16_t)(followers.masks[break_class] | (1u << follower));
                }
            }
        }
    }
    return followers;
}

constexpr BreakClassFollowers BREAK_CLASS_FOLLOWERS = break_class_followers_make(&CLUSTER_STATE_TABLE);

// `code_point` is below UNICODE_CODE_POINT_COUNT.
static uint32_t code_point_record(uint32_t code_point) {
    uint32_t block_index = UNICODE_BLOCK_INDICES[code_point >> UNICODE_BLOCK_SHIFT];
    uint32_t run = (code_point >> UNICODE_RUN_SHIFT) & (UNICODE_BLOCK_RUN_COUNT - 1);
    uint32_t record_index = UNICODE_RUN_INDICES[block_index * UNICODE_BLOCK_RUN_COUNT + run];
    return UNICODE_RECORDS[record_index + (code_point & (UNICODE_RUN_RECORD_COUNT - 1))];
}

static BreakClass record_break_class(uint32_t record) {
    return (BreakClass)(record & RECORD_BREAK_CLASS_MASK);
}

// Whether the code point at `offset` is a pictograph that ends within the size limit of the cluster
// at data[0]. Kept out of line because joiners are rare: inlined, this makes the loop of
// cluster_next_text slower for every text (8 % for CJK).
[[gnu::noinline]] static bool cluster_has_room_for_pictograph_at(const uint8_t *data, uint64_t available_size,
                                                                 uint64_t offset) {
    if (offset >= available_size) return false;
    DecodedCodePoint following = utf8_decode(data + offset, available_size - offset);
    if (following.code_point == INVALID_CODE_POINT || offset + following.size > CLUSTER_SIZE_LIMIT) return false;
    uint32_t pictograph_bits = code_point_record(following.code_point) & (RECORD_BREAK_CLASS_MASK | RECORD_IS_INVISIBLE);
    return pictograph_bits == (uint32_t)BreakClass::ExtendedPictographic;
}

// The Text cluster whose first code point is `first`.
static Cluster cluster_next_text(const uint8_t *data, uint64_t available_size, DecodedCodePoint first,
                                 uint32_t first_record) {
    ClusterState state = cluster_state_next(ClusterState::Prepend, first_record);
    // The exceptions for Invisible code points that hold for the whole cluster.
    uint32_t kept_flags = 0;
    if ((first_record & RECORD_IS_OTHER_SCRIPT_LETTER) != 0) kept_flags |= RECORD_IS_KEPT_IN_OTHER_SCRIPT;
    if (first.code_point == FLAG_BASE) kept_flags |= RECORD_IS_KEPT_AFTER_FLAG;
    bool is_wide = (first_record & RECORD_IS_WIDE) != 0;
    if (record_break_class(first_record) == BreakClass::RegionalIndicator) is_wide = true;

    uint32_t previous_record = first_record;
    uint32_t size = first.size;
    while (size < available_size) {
        // ASCII continues nothing but a Prepend, which is rare enough to leave to the tables.
        if (data[size] < 0x80 && state != ClusterState::Prepend) break;
        DecodedCodePoint next = utf8_decode(data + size, available_size - size);
        if (next.code_point == INVALID_CODE_POINT || size + next.size > CLUSTER_SIZE_LIMIT) break;
        uint32_t record = code_point_record(next.code_point);

        if ((record & RECORD_IS_INVISIBLE) != 0) {
            uint32_t applying_flags = kept_flags;
            if ((previous_record & RECORD_IS_EMOJI) != 0) applying_flags |= RECORD_IS_KEPT_AFTER_EMOJI;
            if ((record & applying_flags) == 0) {
                // What is left is GB11, which also needs a pictograph behind the joiner. The joiner
                // is taken only when the next step is certain to take that pictograph as well.
                if ((record & RECORD_IS_KEPT_BETWEEN_PICTOGRAPHS) == 0 || state != ClusterState::Pictographic) break;
                if (!cluster_has_room_for_pictograph_at(data, available_size, size + next.size)) break;
            }
        }

        ClusterState next_state = cluster_state_next(state, record);
        if (next_state == ClusterState::End) break;
        if ((record & RECORD_IS_WIDE) != 0) is_wide = true;
        if (next.code_point == EMOJI_VARIATION_SELECTOR && (previous_record & RECORD_IS_EMOJI) != 0) is_wide = true;
        if (state == ClusterState::PictographicJoiner && next_state == ClusterState::Pictographic) is_wide = true;
        size += next.size;
        state = next_state;
        previous_record = record;
    }
    return Cluster{size, first.code_point, (uint8_t)(is_wide ? 2 : 1), ClusterKind::Text};
}

// The cluster at data[0] when that is not an ASCII control code. Kept out of line and reached by a
// tail call so that cluster_next needs no stack frame: inlined, the registers this function uses
// would be saved and restored for every ASCII character as well.
[[gnu::noinline]] static Cluster cluster_next_from_tables(const uint8_t *data, uint64_t available_size) {
    DecodedCodePoint first = utf8_decode(data, available_size);
    if (first.code_point == INVALID_CODE_POINT) return Cluster{1, data[0], 2, ClusterKind::InvalidByte};
    uint32_t record = code_point_record(first.code_point);
    if ((record & RECORD_IS_INVISIBLE) != 0) {
        uint8_t digit_count = first.code_point <= 0xFFFF ? 4 : 6;
        return Cluster{first.size, first.code_point, digit_count, ClusterKind::Invisible};
    }
    if (record_break_class(record) == BreakClass::Control) {
        return Cluster{first.size, first.code_point, 4, ClusterKind::ControlCode};
    }
    return cluster_next_text(data, available_size, first, record);
}

Cluster cluster_next(const uint8_t *data, uint64_t available_size) {
    ASSERT(available_size >= 1);
    uint8_t first_byte = data[0];
    if (first_byte < 0x80) {
        if (first_byte == '\t') return Cluster{1, first_byte, 0, ClusterKind::TabCharacter};
        if (first_byte < 0x20 || first_byte == 0x7F) return Cluster{1, first_byte, 2, ClusterKind::ControlCode};
        // No ASCII character continues the cluster of a printable one; anything else might.
        if (available_size == 1 || data[1] < 0x80) return Cluster{1, first_byte, 1, ClusterKind::Text};
    }
    [[clang::musttail]] return cluster_next_from_tables(data, available_size);
}

// An Invisible code point that no exception keeps inside a Text cluster.
static bool record_is_always_alone(uint32_t record) {
    return (record & (RECORD_IS_INVISIBLE | RECORD_KEPT_MASK)) == RECORD_IS_INVISIBLE;
}

// Whether a code point with `record` can be in one cluster with the code point directly in front
// of it, which has `previous_record`. False means that a cluster boundary lies between them
// whatever stands around them.
static bool records_can_share_cluster(uint32_t previous_record, uint32_t record) {
    if (record_is_always_alone(previous_record) || record_is_always_alone(record)) return false;
    uint32_t followers = BREAK_CLASS_FOLLOWERS.masks[previous_record & RECORD_BREAK_CLASS_MASK];
    return ((followers >> (record & RECORD_BREAK_CLASS_MASK)) & 1) != 0;
}

// The nearest cluster boundary at or in front of `step_offset` that can be told without knowing
// where the clusters in front of it start. `step_offset` is below text.size and is where a
// utf8_decode step begins. INVALID_OFFSET when it lies more than `lookbehind_limit` bytes in front.
static uint64_t cluster_find_certain_start(String text, uint64_t step_offset, uint64_t lookbehind_limit) {
    uint64_t offset = step_offset;
    if (offset == 0 || (text.data[offset] < 0x80 && text.data[offset - 1] < 0x80)) return offset;
    DecodedCodePoint current = utf8_decode(text.data + offset, text.size - offset);
    if (current.code_point == INVALID_CODE_POINT) return offset;
    uint32_t record = code_point_record(current.code_point);
    while (offset > 0) {
        uint64_t previous_offset = utf8_step_start(text, offset - 1);
        DecodedCodePoint previous = utf8_decode(text.data + previous_offset, text.size - previous_offset);
        if (previous.code_point == INVALID_CODE_POINT) break;
        uint32_t previous_record = code_point_record(previous.code_point);
        if (!records_can_share_cluster(previous_record, record)) break;
        if (step_offset - previous_offset > lookbehind_limit) return INVALID_OFFSET;
        offset = previous_offset;
        record = previous_record;
    }
    return offset;
}

uint64_t cluster_certain_start_at_or_before(String text, uint64_t offset, uint64_t lookbehind_limit) {
    ASSERT(offset <= text.size);
    if (offset == text.size) return offset;
    return cluster_find_certain_start(text, utf8_step_start(text, offset), lookbehind_limit);
}

uint64_t cluster_start_at_or_before(String text, uint64_t offset) {
    ASSERT(offset <= text.size);
    if (offset == text.size) return offset;
    uint64_t step_offset = utf8_step_start(text, offset);
    uint64_t start = cluster_find_certain_start(text, step_offset, UINT64_MAX);
    // The size limit makes the boundaries inside a long cluster depend on where it began, so they
    // are found by walking forward from a start that is certain.
    while (start < step_offset) {
        uint64_t end = start + cluster_next(text.data + start, text.size - start).size;
        if (end > offset) break;
        start = end;
    }
    return start;
}

uint64_t cluster_start_before(String text, uint64_t offset) {
    ASSERT(offset > 0 && offset <= text.size);
    return cluster_start_at_or_before(text, offset - 1);
}

constexpr uint8_t HEXADECIMAL_DIGITS[16] = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};

uint32_t cluster_write_escape_digits(Cluster cluster, uint8_t *digits, uint64_t capacity) {
    ASSERT(cluster.kind == ClusterKind::ControlCode || cluster.kind == ClusterKind::InvalidByte ||
           cluster.kind == ClusterKind::Invisible);
    uint32_t digit_count = cluster.size == 1 ? 2 : (cluster.code_point <= 0xFFFF ? 4 : 6);
    ASSERT(digit_count == cluster.cell_count);
    if (digit_count > capacity) return 0;
    for (uint32_t index = 0; index < digit_count; index += 1) {
        uint32_t shift = (digit_count - 1 - index) * 4;
        digits[index] = HEXADECIMAL_DIGITS[(cluster.code_point >> shift) & 0xF];
    }
    return digit_count;
}

CodePointClass code_point_class(uint32_t code_point) {
    if (code_point >= UNICODE_CODE_POINT_COUNT) return CodePointClass::Punctuation;
    uint32_t record = code_point_record(code_point);
    return (CodePointClass)((record >> RECORD_CODE_POINT_CLASS_SHIFT) & RECORD_CODE_POINT_CLASS_MASK);
}

CodePointClass cluster_class(Cluster cluster) {
    switch (cluster.kind) {
    case ClusterKind::TabCharacter: return CodePointClass::Whitespace;
    case ClusterKind::ControlCode:
    case ClusterKind::InvalidByte: return CodePointClass::Punctuation;
    case ClusterKind::Text:
    case ClusterKind::Invisible: break;
    }
    return code_point_class(cluster.code_point);
}
