#include <cstdio>
#include <mach-o/dyld.h>
#include <sys/mman.h>
#include <unistd.h>
#include <unicode/uchar.h>
#include <unicode/uregex.h>
#include <unicode/uversion.h>

#include "base/memory.h"
#include "base/string.h"
#include "test.h"
#include "text/unicode.h"
#include "text/utf8.h"

// The oracles are the ICU library of macOS. CMake links a test with its module only, so the object
// file itself asks the linker for the library.
__asm__(".linker_option \"-licucore\"");

constexpr uint32_t CODE_POINT_COUNT = 0x110000;
// SEGMENT_SIZE_LIMIT of view/layout.h: the largest text the cluster_start functions are given.
constexpr uint32_t SEGMENT_SIZE = 8192;
constexpr uint64_t TEXT_SIZE_LIMIT = 1 << 21;

constexpr uint32_t COMBINING_ACUTE = 0x0301;
constexpr uint32_t COMBINING_GRAPHEME_JOINER = 0x034F;
constexpr uint32_t ZERO_WIDTH_NON_JOINER = 0x200C;
constexpr uint32_t ZERO_WIDTH_JOINER = 0x200D;
constexpr uint32_t TEXT_VARIATION_SELECTOR = 0xFE0E;
constexpr uint32_t EMOJI_VARIATION_SELECTOR = 0xFE0F;
constexpr uint32_t FLAG_BASE = 0x1F3F4;
constexpr uint32_t TAG_FIRST = 0xE0020;
constexpr uint32_t TAG_LAST = 0xE007F;

#ifdef __OPTIMIZE__
constexpr bool IS_OPTIMIZED_BUILD = true;
#else
constexpr bool IS_OPTIMIZED_BUILD = false;
#endif

// The unoptimized build and the guarded run are several times slower; they do a fraction of the
// rounds and look at a fraction of the offsets.
static uint64_t round_divisor = 1;

// Timings are printed, not judged, except against bounds 50 times above what an Apple M3 needed for
// the slowest text in the same kind of build: enough to catch an algorithm that stopped being
// linear, and far from what a busy machine produces.
constexpr double CLUSTER_NEXT_NANOSECONDS_PER_BYTE_BOUND = IS_OPTIMIZED_BUILD ? 175.0 : 1300.0;
constexpr double CLUSTER_START_NANOSECONDS_PER_CALL_BOUND = IS_OPTIMIZED_BUILD ? 4600.0 : 23000.0;
constexpr double CLUSTER_START_NANOSECONDS_PER_BYTE_BOUND = IS_OPTIMIZED_BUILD ? 210.0 : 1700.0;

static uint64_t scaled_round_count(uint64_t round_count) {
    return maximum<uint64_t>(round_count / round_divisor, 1);
}

// What ICU says about one code point, and what the definitions of text/unicode.h make of it. Read
// once for every code point: the oracle for kinds, cell counts and classes, and the properties the
// reference rules work with.
struct OracleProperties {
    uint8_t cluster_break;    // UGraphemeClusterBreak
    uint8_t conjunct_break;   // UIndicConjunctBreak
    uint8_t utf8_size;        // 0 for a surrogate
    CodePointClass code_point_class;
    bool is_control_code;
    bool is_invisible;
    bool is_pictographic;
    bool is_emoji;
    bool is_wide;
    bool is_other_script_letter;
    // On the list of the fourth exception: may stay in a cluster that starts with such a letter.
    bool is_other_script_mark;
};

static Array<OracleProperties> oracle_properties;
// False when the ICU of this macOS has another Unicode version than the tables. Then nothing is
// compared with ICU; the tests that need no oracle still run.
static bool oracle_has_table_version;

static bool icu_has_property(uint32_t code_point, UProperty property) {
    return u_hasBinaryProperty((UChar32)code_point, property) != 0;
}

static int32_t icu_script(uint32_t code_point) {
    return u_getIntPropertyValue((UChar32)code_point, UCHAR_SCRIPT);
}

static void oracle_create() {
    UVersionInfo version;
    u_getUnicodeVersion(version);
    oracle_has_table_version = version[0] == UNICODE_VERSION_MAJOR && version[1] == UNICODE_VERSION_MINOR;
    printf("text_unicode: tables have Unicode %u.%u, ICU has %u.%u%s\n", UNICODE_VERSION_MAJOR, UNICODE_VERSION_MINOR,
           (uint32_t)version[0], (uint32_t)version[1],
           oracle_has_table_version ? "" : ": SKIPPING every comparison with ICU; regenerate the tables");

    int32_t latin = icu_script('A');
    int32_t greek = icu_script(0x03A9);
    int32_t cyrillic = icu_script(0x0416);
    int32_t common = icu_script('1');
    oracle_properties = array_create<OracleProperties>(CODE_POINT_COUNT);
    for (uint32_t code_point = 0; code_point < CODE_POINT_COUNT; code_point += 1) {
        OracleProperties *properties = array_append(&oracle_properties);
        int32_t cluster_break = u_getIntPropertyValue((UChar32)code_point, UCHAR_GRAPHEME_CLUSTER_BREAK);
        int8_t category = u_charType((UChar32)code_point);
        uint32_t category_mask = U_MASK(category);
        int32_t width = u_getIntPropertyValue((UChar32)code_point, UCHAR_EAST_ASIAN_WIDTH);
        int32_t script = icu_script(code_point);
        properties->cluster_break = (uint8_t)cluster_break;
        properties->conjunct_break = (uint8_t)u_getIntPropertyValue((UChar32)code_point, UCHAR_INDIC_CONJUNCT_BREAK);
        properties->utf8_size = code_point < 0x80 ? 1 : (code_point < 0x800 ? 2 : (code_point < 0x10000 ? 3 : 4));
        if (code_point >= 0xD800 && code_point <= 0xDFFF) properties->utf8_size = 0;
        if (icu_has_property(code_point, UCHAR_WHITE_SPACE)) {
            properties->code_point_class = CodePointClass::Whitespace;
        } else if ((category_mask & (U_GC_L_MASK | U_GC_M_MASK | U_GC_N_MASK | U_GC_PC_MASK)) != 0) {
            properties->code_point_class = CodePointClass::Word;
        } else {
            properties->code_point_class = CodePointClass::Punctuation;
        }
        properties->is_control_code = category == U_CONTROL_CHAR;
        properties->is_invisible = icu_has_property(code_point, UCHAR_DEFAULT_IGNORABLE_CODE_POINT) ||
                                   category == U_LINE_SEPARATOR || category == U_PARAGRAPH_SEPARATOR ||
                                   (category == U_FORMAT_CHAR && cluster_break != U_GCB_PREPEND) ||
                                   icu_has_property(code_point, UCHAR_NONCHARACTER_CODE_POINT) ||
                                   (category == U_SPACE_SEPARATOR && code_point != 0x0020 && code_point != 0x3000);
        properties->is_pictographic = icu_has_property(code_point, UCHAR_EXTENDED_PICTOGRAPHIC);
        properties->is_emoji = icu_has_property(code_point, UCHAR_EMOJI);
        properties->is_wide = width == U_EA_WIDE || width == U_EA_FULLWIDTH;
        properties->is_other_script_letter = (category_mask & U_GC_L_MASK) != 0 && script != latin && script != greek &&
                                             script != cyrillic && script != common;
        properties->is_other_script_mark = code_point == ZERO_WIDTH_NON_JOINER || code_point == ZERO_WIDTH_JOINER ||
                                           code_point == COMBINING_GRAPHEME_JOINER ||
                                           icu_has_property(code_point, UCHAR_VARIATION_SELECTOR) ||
                                           (code_point >= 0x180B && code_point <= 0x180D) || code_point == 0x180F ||
                                           code_point == 0x17B4 || code_point == 0x17B5;
    }
}

static const OracleProperties *oracle_get(uint32_t code_point) {
    return &oracle_properties.items[code_point];
}

// One step of decoding: a code point, or one byte that is not part of valid UTF-8.
struct ReferenceItem {
    uint32_t code_point;   // the value of the byte when is_invalid
    uint32_t size;
    bool is_invalid;
};

// Reads the code point from the bit pattern and then judges the value, where utf8_decode judges
// the bytes by range.
static ReferenceItem reference_decode(const uint8_t *data, uint64_t available_size) {
    ReferenceItem invalid = {data[0], 1, true};
    uint8_t first = data[0];
    uint32_t size = 0;
    uint32_t code_point = 0;
    uint32_t smallest_for_size = 0;
    if ((first & 0x80) == 0x00) {
        return {first, 1, false};
    } else if ((first & 0xE0) == 0xC0) {
        size = 2;
        code_point = first & 0x1F;
        smallest_for_size = 0x80;
    } else if ((first & 0xF0) == 0xE0) {
        size = 3;
        code_point = first & 0x0F;
        smallest_for_size = 0x800;
    } else if ((first & 0xF8) == 0xF0) {
        size = 4;
        code_point = first & 0x07;
        smallest_for_size = 0x10000;
    } else {
        return invalid;
    }
    if (available_size < size) return invalid;
    for (uint32_t index = 1; index < size; index += 1) {
        if ((data[index] & 0xC0) != 0x80) return invalid;
        code_point = (code_point << 6) | (data[index] & 0x3F);
    }
    if (code_point < smallest_for_size) return invalid;
    if (code_point >= 0xD800 && code_point <= 0xDFFF) return invalid;
    if (code_point > 0x10FFFF) return invalid;
    return {code_point, size, false};
}

static uint8_t reference_cluster_break(const ReferenceItem *item) {
    return oracle_get(item->code_point)->cluster_break;
}

static uint8_t reference_conjunct_break(const ReferenceItem *item) {
    return oracle_get(item->code_point)->conjunct_break;
}

static bool reference_is_control(uint8_t cluster_break) {
    return cluster_break == U_GCB_CONTROL || cluster_break == U_GCB_CR || cluster_break == U_GCB_LF;
}

// The rules of UAX #29 for extended grapheme clusters, one by one as the annex lists them: whether
// there is a boundary between items[index - 1] and items[index], where items[0] is the start of the
// text and 0 < index. Items up to `index` are code points.
static bool reference_is_boundary(const ReferenceItem *items, uint32_t index) {
    uint8_t previous = reference_cluster_break(&items[index - 1]);
    uint8_t current = reference_cluster_break(&items[index]);
    // GB3
    if (previous == U_GCB_CR && current == U_GCB_LF) return false;
    // GB4
    if (reference_is_control(previous)) return true;
    // GB5
    if (reference_is_control(current)) return true;
    // GB6
    if (previous == U_GCB_L && (current == U_GCB_L || current == U_GCB_V || current == U_GCB_LV || current == U_GCB_LVT)) {
        return false;
    }
    // GB7
    if ((previous == U_GCB_LV || previous == U_GCB_V) && (current == U_GCB_V || current == U_GCB_T)) return false;
    // GB8
    if ((previous == U_GCB_LVT || previous == U_GCB_T) && current == U_GCB_T) return false;
    // GB9
    if (current == U_GCB_EXTEND || current == U_GCB_ZWJ) return false;
    // GB9a
    if (current == U_GCB_SPACING_MARK) return false;
    // GB9b
    if (previous == U_GCB_PREPEND) return false;
    // GB9c
    if (reference_conjunct_break(&items[index]) == U_INCB_CONSONANT) {
        bool has_linker = false;
        uint32_t scan_index = index;
        while (scan_index > 0 && (reference_conjunct_break(&items[scan_index - 1]) == U_INCB_EXTEND ||
                                  reference_conjunct_break(&items[scan_index - 1]) == U_INCB_LINKER)) {
            if (reference_conjunct_break(&items[scan_index - 1]) == U_INCB_LINKER) has_linker = true;
            scan_index -= 1;
        }
        bool has_consonant = scan_index > 0 && reference_conjunct_break(&items[scan_index - 1]) == U_INCB_CONSONANT;
        if (has_consonant && has_linker) return false;
    }
    // GB11
    if (previous == U_GCB_ZWJ && oracle_get(items[index].code_point)->is_pictographic) {
        uint32_t scan_index = index - 1;
        while (scan_index > 0 && reference_cluster_break(&items[scan_index - 1]) == U_GCB_EXTEND) scan_index -= 1;
        if (scan_index > 0 && oracle_get(items[scan_index - 1].code_point)->is_pictographic) return false;
    }
    // GB12, GB13
    if (previous == U_GCB_REGIONAL_INDICATOR && current == U_GCB_REGIONAL_INDICATOR) {
        uint32_t indicator_count = 0;
        uint32_t scan_index = index;
        while (scan_index > 0 && reference_cluster_break(&items[scan_index - 1]) == U_GCB_REGIONAL_INDICATOR) {
            indicator_count += 1;
            scan_index -= 1;
        }
        if (indicator_count % 2 == 1) return false;
    }
    // GB999
    return true;
}

// Whether one of the four exceptions of text/unicode.h keeps the Invisible code point items[index]
// inside the Text cluster that starts at items[0]. Items up to `index` are code points.
static bool reference_is_kept(const ReferenceItem *items, uint32_t count, uint32_t index) {
    uint32_t code_point = items[index].code_point;
    if ((code_point == TEXT_VARIATION_SELECTOR || code_point == EMOJI_VARIATION_SELECTOR) &&
        oracle_get(items[index - 1].code_point)->is_emoji) {
        return true;
    }
    if (code_point == ZERO_WIDTH_JOINER && index + 1 < count && !items[index + 1].is_invalid &&
        oracle_get(items[index + 1].code_point)->is_pictographic) {
        uint32_t scan_index = index;
        while (scan_index > 0 && reference_cluster_break(&items[scan_index - 1]) == U_GCB_EXTEND) scan_index -= 1;
        if (scan_index > 0 && oracle_get(items[scan_index - 1].code_point)->is_pictographic) return true;
    }
    if (code_point >= TAG_FIRST && code_point <= TAG_LAST && items[0].code_point == FLAG_BASE) return true;
    return oracle_get(code_point)->is_other_script_mark && oracle_get(items[0].code_point)->is_other_script_letter;
}

struct ReferenceCluster {
    Cluster cluster;
    uint32_t item_count;
};

// The cluster that starts at items[0] as text/unicode.h defines it: the rules of UAX #29 applied to
// the text from items[0] on, with the deviations of the header on top. Where the header keeps a
// joiner only together with the code point behind it, the cluster is first formed without that
// condition and then loses a joiner it ends with. `count` is at least 1.
static ReferenceCluster reference_cluster_next(const ReferenceItem *items, uint32_t count) {
    ReferenceItem first = items[0];
    if (first.is_invalid) return {{1, first.code_point, 2, ClusterKind::InvalidByte}, 1};
    const OracleProperties *first_properties = oracle_get(first.code_point);
    if (first.code_point == '\t') return {{1, first.code_point, 0, ClusterKind::TabCharacter}, 1};
    if (first_properties->is_control_code) {
        uint8_t digit_count = first.size == 1 ? 2 : 4;
        return {{first.size, first.code_point, digit_count, ClusterKind::ControlCode}, 1};
    }
    if (first_properties->is_invisible) {
        uint8_t digit_count = first.code_point <= 0xFFFF ? 4 : 6;
        return {{first.size, first.code_point, digit_count, ClusterKind::Invisible}, 1};
    }

    uint32_t item_count = 1;
    uint32_t size = first.size;
    while (item_count < count) {
        ReferenceItem next = items[item_count];
        if (next.is_invalid) break;
        if (reference_is_boundary(items, item_count)) break;
        if (oracle_get(next.code_point)->is_invisible && !reference_is_kept(items, count, item_count)) break;
        if (size + next.size > CLUSTER_SIZE_LIMIT) break;
        size += next.size;
        item_count += 1;
    }
    // Only rule GB11 keeps a joiner in a cluster that does not start with a letter of another
    // script, and one at the end has lost the pictograph it joins to: to the size limit.
    if (items[item_count - 1].code_point == ZERO_WIDTH_JOINER && !first_properties->is_other_script_letter) {
        size -= items[item_count - 1].size;
        item_count -= 1;
    }

    bool is_wide = first_properties->cluster_break == U_GCB_REGIONAL_INDICATOR;
    for (uint32_t index = 0; index < item_count; index += 1) {
        const OracleProperties *properties = oracle_get(items[index].code_point);
        if (properties->is_wide) is_wide = true;
        if (index == 0) continue;
        const OracleProperties *previous_properties = oracle_get(items[index - 1].code_point);
        if (items[index].code_point == EMOJI_VARIATION_SELECTOR && previous_properties->is_emoji) is_wide = true;
        if (items[index - 1].code_point == ZERO_WIDTH_JOINER && properties->is_pictographic) is_wide = true;
    }
    return {{size, first.code_point, (uint8_t)(is_wide ? 2 : 1), ClusterKind::Text}, item_count};
}

static bool clusters_are_equal(Cluster first, Cluster second) {
    return first.size == second.size && first.code_point == second.code_point && first.cell_count == second.cell_count &&
           first.kind == second.kind;
}

// Scratch memory of the tests, reserved once for the whole run. The texts that the cluster
// functions read are not here but between fences.
static Array<uint8_t> scratch_text;
static Array<ReferenceItem> scratch_items;
static Array<uint8_t> scratch_boundary_flags;
static Array<uint8_t> scratch_oracle_flags;
static Array<UChar> scratch_units;
static Array<uint32_t> scratch_unit_items;

static void text_append_code_point(Array<uint8_t> *text, uint32_t code_point) {
    uint8_t bytes[4];
    uint32_t size = utf8_encode(code_point, bytes, sizeof(bytes));
    uint8_t *added = array_append(text, size);
    ASSERT(added != nullptr);
    memcpy(added, bytes, size);
}

static void text_append_code_points(Array<uint8_t> *text, const uint32_t *code_points, uint64_t count) {
    for (uint64_t index = 0; index < count; index += 1) text_append_code_point(text, code_points[index]);
}

static void text_append_repeated(Array<uint8_t> *text, uint32_t code_point, uint64_t count) {
    for (uint64_t index = 0; index < count; index += 1) text_append_code_point(text, code_point);
}

static String array_string(const Array<uint8_t> *text) {
    return String{text->items, text->count};
}

static void items_decode(String text, Array<ReferenceItem> *items) {
    items->count = 0;
    for (uint64_t offset = 0; offset < text.size;) {
        ReferenceItem *item = array_append(items);
        ASSERT(item != nullptr);
        *item = reference_decode(text.data + offset, text.size - offset);
        offset += item->size;
    }
}

// Accessible memory between two inaccessible pages. A text placed at its start faults when it is
// read in front, a text placed at its end when it is read behind: in every run, guarded or not.
struct FencedMemory {
    uint8_t *reserved;
    uint64_t reserved_size;
    uint8_t *start;
    uint64_t size;
};

static FencedMemory fence;

static FencedMemory fenced_memory_create(uint64_t size) {
    uint64_t page_size = memory_round_up_to_page(1);
    FencedMemory memory = {};
    memory.size = memory_round_up_to_page(size);
    memory.reserved_size = memory.size + page_size;
    memory.reserved = memory_reserve(memory.reserved_size);
    int32_t result = mprotect(memory.reserved, page_size, PROT_NONE);
    ASSERT(result == 0);
    memory.start = memory.reserved + page_size;
    return memory;
}

static void fenced_memory_destroy(FencedMemory *memory) {
    memory_release(memory->reserved, memory->reserved_size);
    *memory = {};
}

static String fenced_memory_place_at_start(const FencedMemory *memory, String text) {
    ASSERT(text.size <= memory->size);
    if (text.size > 0) memcpy(memory->start, text.data, text.size);
    return String{memory->start, text.size};
}

static String fenced_memory_place_at_end(const FencedMemory *memory, String text) {
    ASSERT(text.size <= memory->size);
    uint8_t *data = memory->start + memory->size - text.size;
    if (text.size > 0) memcpy(data, text.data, text.size);
    return String{data, text.size};
}

constexpr uint32_t REPORTED_TEXT_LIMIT = 12;
static uint32_t reported_text_count = 0;

// Prints what is needed to replay a failed round. A test that enumerates its texts passes seed 0 and
// the index of the text as the round.
static void text_report(const char *test_name, uint64_t seed, uint64_t round, String text) {
    constexpr uint64_t REPORTED_SIZE_LIMIT = 96;
    if (reported_text_count == REPORTED_TEXT_LIMIT) return;
    reported_text_count += 1;
    fprintf(stderr, "%s: seed %llu, round %llu, %llu bytes:", test_name, (unsigned long long)seed, (unsigned long long)round,
            (unsigned long long)text.size);
    uint64_t reported_size = minimum(text.size, REPORTED_SIZE_LIMIT);
    for (uint64_t offset = 0; offset < reported_size; offset += 1) fprintf(stderr, " %02X", text.data[offset]);
    fprintf(stderr, "%s\n", text.size > REPORTED_SIZE_LIMIT ? " ..." : "");
}

// Whether iterating cluster_next over `text` gives exactly the clusters of the reference.
static bool clusters_match_reference(String text) {
    items_decode(text, &scratch_items);
    uint32_t item_count = (uint32_t)scratch_items.count;
    uint32_t item_index = 0;
    uint64_t offset = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        ReferenceCluster expected = reference_cluster_next(scratch_items.items + item_index, item_count - item_index);
        if (!clusters_are_equal(cluster, expected.cluster)) return false;
        offset += cluster.size;
        item_index += expected.item_count;
    }
    return true;
}

// What must hold without any knowledge of Unicode properties: clusters cover the text without gaps,
// are made of whole decoding steps, stay within the size limit, and every invalid byte is one
// InvalidByte cluster of its own.
static bool clusters_follow_steps(String text) {
    uint64_t offset = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        if (cluster.size == 0 || cluster.size > text.size - offset || cluster.size > CLUSTER_SIZE_LIMIT) return false;
        ReferenceItem first = reference_decode(text.data + offset, text.size - offset);
        if (first.is_invalid) {
            if (cluster.kind != ClusterKind::InvalidByte || cluster.size != 1) return false;
            if (cluster.code_point != text.data[offset] || cluster.cell_count != 2) return false;
        } else {
            if (cluster.kind == ClusterKind::InvalidByte || cluster.code_point != first.code_point) return false;
            if ((cluster.kind == ClusterKind::TabCharacter) != (cluster.cell_count == 0)) return false;
            if (cluster.kind != ClusterKind::Text && cluster.size != first.size) return false;
            uint64_t step_offset = offset;
            while (step_offset < offset + cluster.size) {
                ReferenceItem item = reference_decode(text.data + step_offset, text.size - step_offset);
                if (item.is_invalid) return false;
                step_offset += item.size;
            }
            if (step_offset != offset + cluster.size) return false;
        }
        offset += cluster.size;
    }
    return true;
}

// cluster_next promises to read at most CLUSTER_SIZE_LIMIT + 4 bytes, and behind the cluster no more
// than 4 bytes, or 7 when U+200D follows it: whether every cluster of `text` comes out the same
// when only those bytes lie in front of the fence, and when the caller passes no more than the
// first CLUSTER_SIZE_LIMIT + 4. `text` itself is outside the fenced memory.
static bool clusters_need_no_more_bytes(String text) {
    constexpr uint64_t READ_SIZE_LIMIT = CLUSTER_SIZE_LIMIT + 4;
    static const uint8_t JOINER[] = {0xE2, 0x80, 0x8D};
    uint64_t offset = 0;
    while (offset < text.size) {
        uint64_t left_size = text.size - offset;
        Cluster expected = cluster_next(text.data + offset, left_size);
        bool is_before_joiner = left_size - expected.size >= sizeof(JOINER) &&
                                memcmp(text.data + offset + expected.size, JOINER, sizeof(JOINER)) == 0;
        uint64_t read_size = minimum<uint64_t>(expected.size + (is_before_joiner ? 7 : 4), READ_SIZE_LIMIT);
        if (left_size > read_size) {
            String readable = fenced_memory_place_at_end(&fence, String{text.data + offset, read_size});
            if (!clusters_are_equal(cluster_next(readable.data, left_size), expected)) return false;
        }
        if (left_size > READ_SIZE_LIMIT) {
            String readable = fenced_memory_place_at_end(&fence, String{text.data + offset, READ_SIZE_LIMIT});
            if (!clusters_are_equal(cluster_next(readable.data, READ_SIZE_LIMIT), expected)) return false;
        }
        offset += expected.size;
    }
    return true;
}

// Whether no Text cluster of `text` ends with U+200D, where the joiner would leave no mark on screen.
// `text` has no letter of another script, behind which a joiner may stay whatever follows.
static bool clusters_hide_no_joiner(String text) {
    static const uint8_t JOINER[] = {0xE2, 0x80, 0x8D};
    uint64_t offset = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        offset += cluster.size;
        if (cluster.kind != ClusterKind::Text || cluster.size < sizeof(JOINER)) continue;
        if (memcmp(text.data + offset - sizeof(JOINER), JOINER, sizeof(JOINER)) == 0) return false;
    }
    return true;
}

// A call of a cluster_start function near the end of a long pathological text walks all of it, so
// asking at every offset of such a text is quadratic. Most of them are asked at a sample.
constexpr uint64_t SAMPLE_STRIDE = 61;

// Compares both cluster_start functions with the boundaries that iterating cluster_next from
// offset 0 gives, with the text at either fence. With `stride` 1 every offset is asked; otherwise
// every offset near either end of the text and every `stride`-th between. Returns the number of
// wrong answers.
static uint64_t cluster_starts_count_mismatches(String text, uint64_t stride) {
    constexpr uint64_t DENSE_START_SIZE = 300;
    constexpr uint64_t DENSE_END_SIZE = 80;
    ASSERT(text.size < scratch_boundary_flags.capacity);
    uint8_t *is_boundary = scratch_boundary_flags.items;
    memset(is_boundary, 0, text.size + 1);
    String at_end = fenced_memory_place_at_end(&fence, text);
    uint64_t cluster_offset = 0;
    while (cluster_offset < at_end.size) {
        is_boundary[cluster_offset] = 1;
        cluster_offset += cluster_next(at_end.data + cluster_offset, at_end.size - cluster_offset).size;
    }
    is_boundary[0] = 1;
    is_boundary[text.size] = 1;

    uint64_t mismatch_count = 0;
    for (uint32_t placement = 0; placement < 2; placement += 1) {
        String placed = placement == 0 ? at_end : fenced_memory_place_at_start(&fence, text);
        uint64_t boundary_before = 0;
        for (uint64_t offset = 0; offset <= placed.size; offset += 1) {
            uint64_t boundary_at_or_before = is_boundary[offset] ? offset : boundary_before;
            bool is_asked = offset < DENSE_START_SIZE || placed.size - offset < DENSE_END_SIZE || offset % stride == 0;
            if (is_asked) {
                if (cluster_start_at_or_before(placed, offset) != boundary_at_or_before) mismatch_count += 1;
                if (offset > 0 && cluster_start_before(placed, offset) != boundary_before) mismatch_count += 1;
                // With a limit: a boundary no further in front than the limit allows, or none; without
                // one never none.
                static const uint64_t LOOKBEHIND_LIMITS[] = {0, 5, 64, UINT64_MAX};
                for (uint64_t lookbehind_limit : LOOKBEHIND_LIMITS) {
                    uint64_t start = cluster_certain_start_at_or_before(placed, offset, lookbehind_limit);
                    if (start == INVALID_OFFSET) {
                        if (lookbehind_limit == UINT64_MAX) mismatch_count += 1;
                    } else if (start > boundary_at_or_before || !is_boundary[start] ||
                               (offset - start > 3 && offset - start - 3 > lookbehind_limit)) {
                        mismatch_count += 1;
                    }
                }
            }
            boundary_before = boundary_at_or_before;
        }
    }
    return mismatch_count;
}

static URegularExpression *icu_cluster_expression_open() {
    const UChar pattern[] = {u'\\', u'X'};
    UErrorCode status = U_ZERO_ERROR;
    URegularExpression *expression = uregex_open(pattern, 2, 0, nullptr, &status);
    return U_SUCCESS(status) ? expression : nullptr;
}

// Sets is_boundary[index] for every item index at which the pattern \X of ICU, which matches one
// extended grapheme cluster, starts or ends a match; that includes 0 and `count`. The items are
// code points. False when ICU reports an error or does not cover the text with matches.
static bool icu_find_boundaries(URegularExpression *expression, const ReferenceItem *items, uint32_t count,
                                uint8_t *is_boundary) {
    ASSERT(count <= SEGMENT_SIZE);
    scratch_units.count = 0;
    scratch_unit_items.count = 0;
    for (uint32_t index = 0; index < count; index += 1) {
        uint32_t code_point = items[index].code_point;
        if (code_point < 0x10000) {
            *array_append(&scratch_units) = (UChar)code_point;
            *array_append(&scratch_unit_items) = index;
        } else {
            *array_append(&scratch_units) = (UChar)(0xD800 + ((code_point - 0x10000) >> 10));
            *array_append(&scratch_units) = (UChar)(0xDC00 + ((code_point - 0x10000) & 0x3FF));
            *array_append(&scratch_unit_items) = index;
            *array_append(&scratch_unit_items) = INVALID_INDEX;
        }
    }
    *array_append(&scratch_unit_items) = count;
    memset(is_boundary, 0, count + 1);
    is_boundary[0] = 1;
    if (count == 0) return true;

    UErrorCode status = U_ZERO_ERROR;
    int32_t unit_count = (int32_t)scratch_units.count;
    uregex_setText(expression, scratch_units.items, unit_count, &status);
    int32_t matched_unit_count = 0;
    while (uregex_findNext(expression, &status)) {
        int32_t match_start = uregex_start(expression, 0, &status);
        int32_t match_end = uregex_end(expression, 0, &status);
        if (U_FAILURE(status) || match_start != matched_unit_count) return false;
        if (match_end <= match_start || match_end > unit_count) return false;
        uint32_t item_index = scratch_unit_items.items[match_end];
        if (item_index == INVALID_INDEX) return false;
        is_boundary[item_index] = 1;
        matched_unit_count = match_end;
    }
    return U_SUCCESS(status) && matched_unit_count == unit_count;
}

// Code points to draw random texts from: for every combination of the properties that the cluster
// rules, the cell rules and the classes look at, the first and the last code point that has it and
// one more picked at random. Each group holds the code points that the rules treat alike, so that
// a text drawn from a few groups repeats the same few break classes and reaches the states that
// need a longer run.
constexpr uint32_t ALPHABET_CODE_POINT_LIMIT = 2048;
constexpr uint32_t ALPHABET_GROUP_LIMIT = 128;
constexpr uint32_t ALPHABET_SAMPLE_LIMIT = 1024;

struct AlphabetGroup {
    uint64_t key;
    uint32_t first_index;   // in Alphabet.code_points
    uint32_t code_point_count;
};

struct Alphabet {
    uint32_t code_points[ALPHABET_CODE_POINT_LIMIT];
    uint32_t code_point_count;
    AlphabetGroup groups[ALPHABET_GROUP_LIMIT];
    uint32_t group_count;
};

struct AlphabetSample {
    uint64_t key;
    uint64_t group_key;
    uint32_t first;
    uint32_t last;
    uint32_t picked;
    uint32_t member_count;
};

static Alphabet alphabet;

static uint64_t alphabet_group_key(uint32_t code_point) {
    const OracleProperties *properties = oracle_get(code_point);
    uint64_t key = properties->cluster_break;
    key |= (uint64_t)properties->conjunct_break << 8;
    key |= (uint64_t)properties->is_pictographic << 16;
    key |= (uint64_t)properties->is_invisible << 17;
    key |= (uint64_t)properties->is_other_script_mark << 18;
    key |= (uint64_t)(code_point == TEXT_VARIATION_SELECTOR || code_point == EMOJI_VARIATION_SELECTOR) << 19;
    key |= (uint64_t)(code_point >= TAG_FIRST && code_point <= TAG_LAST) << 20;
    key |= (uint64_t)(code_point == FLAG_BASE) << 21;
    key |= (uint64_t)(code_point == '\t') << 22;
    return key;
}

static uint64_t alphabet_sample_key(uint32_t code_point) {
    const OracleProperties *properties = oracle_get(code_point);
    uint64_t key = alphabet_group_key(code_point);
    key |= (uint64_t)properties->is_emoji << 32;
    key |= (uint64_t)properties->is_wide << 33;
    key |= (uint64_t)properties->is_other_script_letter << 34;
    key |= (uint64_t)properties->is_control_code << 35;
    key |= (uint64_t)properties->code_point_class << 36;
    key |= (uint64_t)properties->utf8_size << 40;
    key |= (uint64_t)(code_point == EMOJI_VARIATION_SELECTOR) << 44;
    return key;
}

static void alphabet_add_code_point(AlphabetGroup *group, uint32_t code_point) {
    for (uint32_t index = 0; index < group->code_point_count; index += 1) {
        if (alphabet.code_points[group->first_index + index] == code_point) return;
    }
    ASSERT(alphabet.code_point_count < ALPHABET_CODE_POINT_LIMIT);
    alphabet.code_points[alphabet.code_point_count] = code_point;
    alphabet.code_point_count += 1;
    group->code_point_count += 1;
}

static void alphabet_create() {
    Array<AlphabetSample> samples = array_create<AlphabetSample>(ALPHABET_SAMPLE_LIMIT);
    HashIndex samples_by_key = hash_index_create(ALPHABET_SAMPLE_LIMIT);
    uint64_t random_state = 2024;
    for (uint32_t code_point = 0; code_point < CODE_POINT_COUNT; code_point += 1) {
        if (oracle_get(code_point)->utf8_size == 0) continue;
        uint64_t key = alphabet_sample_key(code_point);
        HashProbe probe;
        uint32_t sample_index = hash_index_first(&samples_by_key, key, &probe);
        if (sample_index == INVALID_INDEX) {
            sample_index = (uint32_t)samples.count;
            AlphabetSample *added = array_append(&samples);
            ASSERT(added != nullptr);
            *added = {key, alphabet_group_key(code_point), code_point, code_point, code_point, 0};
            bool is_inserted = hash_index_insert(&samples_by_key, key, sample_index);
            ASSERT(is_inserted);
        }
        AlphabetSample *sample = &samples.items[sample_index];
        sample->last = code_point;
        sample->member_count += 1;
        // Every member of a combination is picked with the same probability.
        if (random_next(&random_state) % sample->member_count == 0) sample->picked = code_point;
    }

    alphabet = {};
    for (uint64_t sample_index = 0; sample_index < samples.count; sample_index += 1) {
        uint64_t group_key = samples.items[sample_index].group_key;
        bool is_known = false;
        for (uint32_t group_index = 0; group_index < alphabet.group_count; group_index += 1) {
            if (alphabet.groups[group_index].key == group_key) is_known = true;
        }
        if (is_known) continue;
        ASSERT(alphabet.group_count < ALPHABET_GROUP_LIMIT);
        AlphabetGroup *group = &alphabet.groups[alphabet.group_count];
        alphabet.group_count += 1;
        *group = {group_key, alphabet.code_point_count, 0};
        for (uint64_t member_index = sample_index; member_index < samples.count; member_index += 1) {
            const AlphabetSample *sample = &samples.items[member_index];
            if (sample->group_key != group_key) continue;
            alphabet_add_code_point(group, sample->first);
            alphabet_add_code_point(group, sample->last);
            alphabet_add_code_point(group, sample->picked);
        }
    }
    printf("text_unicode: alphabet of %u code points in %u groups, from %llu property combinations\n",
           alphabet.code_point_count, alphabet.group_count, (unsigned long long)samples.count);
    hash_index_destroy(&samples_by_key);
    array_destroy(&samples);
}

// The index of the group of `code_point`, which is in the alphabet.
static uint32_t alphabet_find_group(uint32_t code_point) {
    uint64_t key = alphabet_group_key(code_point);
    uint32_t group_index = 0;
    while (group_index < alphabet.group_count && alphabet.groups[group_index].key != key) group_index += 1;
    ASSERT(group_index < alphabet.group_count);
    return group_index;
}

// Replaces `text` with random code points of at most `size_limit` bytes. Most texts are a few code
// points long and some are long enough to run into the size limit of a cluster.
static void alphabet_write_text(uint64_t *random_state, Array<uint8_t> *text, uint64_t size_limit) {
    constexpr uint32_t THEME_GROUP_LIMIT = 4;
    uint32_t theme_group_indices[THEME_GROUP_LIMIT] = {};
    uint32_t theme_group_count = (uint32_t)(random_next(random_state) % (THEME_GROUP_LIMIT + 1));
    for (uint32_t index = 0; index < theme_group_count; index += 1) {
        theme_group_indices[index] = (uint32_t)(random_next(random_state) % alphabet.group_count);
    }
    uint64_t code_point_count = 1 + random_next(random_state) % 12;
    if (random_next(random_state) % 4 == 0) code_point_count = 1 + random_next(random_state) % 90;

    text->count = 0;
    for (uint64_t index = 0; index < code_point_count && text->count + 4 <= size_limit; index += 1) {
        uint32_t code_point;
        if (theme_group_count == 0 || random_next(random_state) % 8 == 0) {
            code_point = alphabet.code_points[random_next(random_state) % alphabet.code_point_count];
        } else {
            uint32_t group_index = theme_group_indices[random_next(random_state) % theme_group_count];
            const AlphabetGroup *group = &alphabet.groups[group_index];
            code_point = alphabet.code_points[group->first_index + random_next(random_state) % group->code_point_count];
        }
        text_append_code_point(text, code_point);
    }
}

// Damages `text` in up to three places so that it holds invalid bytes of every kind: stray
// continuation bytes, lead bytes without their continuation, sequences cut short, overlong forms.
static void text_corrupt(uint64_t *random_state, Array<uint8_t> *text) {
    static const uint8_t BYTES[] = {0x80, 0x8F, 0x90, 0x9F, 0xA0, 0xBF, 0xC0, 0xC1, 0xC2, 0xDF, 0xE0,
                                    0xE1, 0xED, 0xEF, 0xF0, 0xF1, 0xF4, 0xF5, 0xF8, 0xFF, 'a',  '\t'};
    uint64_t change_count = 1 + random_next(random_state) % 3;
    for (uint64_t change = 0; change < change_count; change += 1) {
        uint8_t byte = BYTES[random_next(random_state) % sizeof(BYTES)];
        uint64_t change_kind = random_next(random_state) % 3;
        if (change_kind == 0 || text->count == 0) {
            uint8_t *inserted = array_insert(text, random_next(random_state) % (text->count + 1));
            ASSERT(inserted != nullptr);
            *inserted = byte;
        } else if (change_kind == 1) {
            text->items[random_next(random_state) % text->count] = byte;
        } else {
            array_remove(text, random_next(random_state) % text->count);
        }
    }
}

// Whether the clusters of `code_points`, encoded as UTF-8, are exactly `expected`, and both
// cluster_start functions agree with them at every offset.
static bool code_points_have_clusters(const uint32_t *code_points, uint64_t code_point_count, const Cluster *expected,
                                      uint64_t expected_count) {
    scratch_text.count = 0;
    text_append_code_points(&scratch_text, code_points, code_point_count);
    String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
    uint64_t offset = 0;
    for (uint64_t index = 0; index < expected_count; index += 1) {
        if (offset >= text.size) return false;
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        if (!clusters_are_equal(cluster, expected[index])) return false;
        offset += cluster.size;
    }
    return offset == text.size && cluster_starts_count_mismatches(array_string(&scratch_text), 1) == 0;
}

#define CHECK_CLUSTERS(code_points, ...)                                                                                    \
    do {                                                                                                                    \
        const uint32_t checked_code_points[] = code_points;                                                                 \
        const Cluster checked_clusters[] = {__VA_ARGS__};                                                                   \
        CHECK(code_points_have_clusters(checked_code_points, sizeof(checked_code_points) / sizeof(uint32_t),                \
                                        checked_clusters, sizeof(checked_clusters) / sizeof(Cluster)));                     \
    } while (false)

#define CODE_POINTS(...) {__VA_ARGS__}

static void command_append_quoted(StringBuilder *command, String argument) {
    string_builder_append_byte(command, '\'');
    for (uint64_t offset = 0; offset < argument.size; offset += 1) {
        if (argument.data[offset] == '\'') {
            string_builder_append(command, string_literal("'\\''"));
        } else {
            string_builder_append_byte(command, argument.data[offset]);
        }
    }
    string_builder_append_byte(command, '\'');
}

// The checked-in tables are what the generator writes: run from where the build puts it, next to
// this executable, it must produce src/text/unicode_tables.inc byte for byte. The working directory
// is the root of the sources, as ctest sets it.
static void test_tables_against_generator() {
    if (!oracle_has_table_version) return;
    Arena arena = arena_create(1 << 20);
    char executable_path[4096];
    uint32_t executable_path_capacity = sizeof(executable_path);
    String generator_path = {};
    const char *generator_c_string = nullptr;
    if (_NSGetExecutablePath(executable_path, &executable_path_capacity) == 0) {
        String directory = path_directory(string_from_c_string(executable_path));
        generator_path = path_join(directory, string_literal("generate_unicode_tables"), &arena);
        if (generator_path.data != nullptr) generator_c_string = string_to_c_string(generator_path, &arena);
    }
    if (generator_c_string == nullptr || access(generator_c_string, X_OK) != 0) {
        printf("text_unicode: generate_unicode_tables is not next to this test: "
               "SKIPPING the comparison of the tables with its output\n");
        arena_destroy(&arena);
        return;
    }

    String output_directory = test_directory_create(&arena);
    String output_path = path_join(output_directory, string_literal("unicode_tables.inc"), &arena);
    StringBuilder command = string_builder_create(16384, &arena);
    command_append_quoted(&command, generator_path);
    string_builder_append_byte(&command, ' ');
    command_append_quoted(&command, output_path);
    String ignored_output = {};
    CHECK(!command.is_truncated);
    CHECK(test_command_run(string_builder_string(&command), &arena, 0, &ignored_output) == 0);

    String generated = {};
    String checked_in = {};
    test_file_read(output_path, &arena, &generated);
    test_file_read(string_literal("src/text/unicode_tables.inc"), &arena, &checked_in);
    CHECK(generated.data != nullptr);
    CHECK(checked_in.data != nullptr);
    bool is_current = generated.data != nullptr && checked_in.data != nullptr && string_equals(generated, checked_in);
    CHECK(is_current);
    if (!is_current) {
        printf("text_unicode: src/text/unicode_tables.inc is not what generate_unicode_tables writes; "
               "regenerate it with the target unicode_tables\n");
    }
    test_directory_remove(output_directory);
    arena_destroy(&arena);
}

// The examples behind the sentences of text/unicode.h, with code points whose properties have been
// stable for many Unicode versions.
static void test_documented_cases() {
    constexpr ClusterKind TEXT = ClusterKind::Text;
    constexpr ClusterKind INVISIBLE = ClusterKind::Invisible;
    constexpr ClusterKind CONTROL = ClusterKind::ControlCode;

    CHECK_CLUSTERS(CODE_POINTS('a', 'b'), {1, 'a', 1, TEXT}, {1, 'b', 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS('e', COMBINING_ACUTE, 'x'), {3, 'e', 1, TEXT}, {1, 'x', 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(COMBINING_ACUTE, COMBINING_ACUTE, 'x'), {4, COMBINING_ACUTE, 1, TEXT}, {1, 'x', 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS('\t', ' '), {1, '\t', 0, ClusterKind::TabCharacter}, {1, ' ', 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS('\r', '\n', 0x00, 0x1F, 0x7F), {1, '\r', 2, CONTROL}, {1, '\n', 2, CONTROL},
                   {1, 0x00, 2, CONTROL}, {1, 0x1F, 2, CONTROL}, {1, 0x7F, 2, CONTROL});
    CHECK_CLUSTERS(CODE_POINTS(0x80, 0x85, 0x9F, 0xA1), {2, 0x80, 4, CONTROL}, {2, 0x85, 4, CONTROL}, {2, 0x9F, 4, CONTROL},
                   {2, 0xA1, 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS('\n', COMBINING_ACUTE), {1, '\n', 2, CONTROL}, {2, COMBINING_ACUTE, 1, TEXT});

    // Invisible: default ignorable, line and paragraph separator, format, noncharacter, space
    // separators other than U+0020 and U+3000.
    CHECK_CLUSTERS(CODE_POINTS('a', 0x00AD, 'b'), {1, 'a', 1, TEXT}, {2, 0x00AD, 4, INVISIBLE}, {1, 'b', 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x2028, 0x2029), {3, 0x2028, 4, INVISIBLE}, {3, 0x2029, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x200B, 0x202E, 0xFEFF), {3, 0x200B, 4, INVISIBLE}, {3, 0x202E, 4, INVISIBLE},
                   {3, 0xFEFF, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0xFDD0, 0xFFFF, 0x1FFFE, 0x10FFFF), {3, 0xFDD0, 4, INVISIBLE}, {3, 0xFFFF, 4, INVISIBLE},
                   {4, 0x1FFFE, 6, INVISIBLE}, {4, 0x10FFFF, 6, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x00A0, 0x2003, 0x0020, 0x3000), {2, 0x00A0, 4, INVISIBLE}, {3, 0x2003, 4, INVISIBLE},
                   {1, 0x0020, 1, TEXT}, {3, 0x3000, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0xE0001, 0xE0FFF), {4, 0xE0001, 6, INVISIBLE}, {4, 0xE0FFF, 6, INVISIBLE});
    // An Invisible code point is exactly one code point long: a mark behind it starts a cluster.
    CHECK_CLUSTERS(CODE_POINTS('a', 0x200B, COMBINING_ACUTE), {1, 'a', 1, TEXT}, {3, 0x200B, 4, INVISIBLE},
                   {2, COMBINING_ACUTE, 1, TEXT});
    // A format character with Grapheme_Cluster_Break Prepend is not Invisible and takes what follows.
    CHECK_CLUSTERS(CODE_POINTS(0x0600, '1', '2'), {3, 0x0600, 1, TEXT}, {1, '2', 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x0600, 0x00A0), {2, 0x0600, 1, TEXT}, {2, 0x00A0, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x0600, '\n'), {2, 0x0600, 1, TEXT}, {1, '\n', 2, CONTROL});
    // Hangul fillers are default ignorable although they are jamo.
    CHECK_CLUSTERS(CODE_POINTS(0x1100, 0x1160, 0x11A8), {3, 0x1100, 2, TEXT}, {3, 0x1160, 4, INVISIBLE},
                   {3, 0x11A8, 1, TEXT});

    // First exception: U+FE0E or U+FE0F directly after a code point with the Emoji property.
    CHECK_CLUSTERS(CODE_POINTS(0x2764, EMOJI_VARIATION_SELECTOR), {6, 0x2764, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x2764, TEXT_VARIATION_SELECTOR), {6, 0x2764, 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x1F600, TEXT_VARIATION_SELECTOR), {7, 0x1F600, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS('#', EMOJI_VARIATION_SELECTOR, 0x20E3), {7, '#', 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS('a', EMOJI_VARIATION_SELECTOR), {1, 'a', 1, TEXT},
                   {3, EMOJI_VARIATION_SELECTOR, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x2764, COMBINING_ACUTE, EMOJI_VARIATION_SELECTOR), {5, 0x2764, 1, TEXT},
                   {3, EMOJI_VARIATION_SELECTOR, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x2764, EMOJI_VARIATION_SELECTOR, EMOJI_VARIATION_SELECTOR), {6, 0x2764, 2, TEXT},
                   {3, EMOJI_VARIATION_SELECTOR, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x1F44D, 0x1F3FD, EMOJI_VARIATION_SELECTOR), {11, 0x1F44D, 2, TEXT});

    // Second exception: U+200D where GB11 applies.
    CHECK_CLUSTERS(CODE_POINTS(0x1F469, ZERO_WIDTH_JOINER, 0x1F680), {11, 0x1F469, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x1F469, 0x1F3FD, ZERO_WIDTH_JOINER, 0x1F680), {15, 0x1F469, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x2764, ZERO_WIDTH_JOINER, 0x2764), {9, 0x2764, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x2764, ZERO_WIDTH_JOINER), {3, 0x2764, 1, TEXT}, {3, ZERO_WIDTH_JOINER, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x2764, ZERO_WIDTH_JOINER, 'a'), {3, 0x2764, 1, TEXT}, {3, ZERO_WIDTH_JOINER, 4, INVISIBLE},
                   {1, 'a', 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS('a', ZERO_WIDTH_JOINER, 0x2764), {1, 'a', 1, TEXT}, {3, ZERO_WIDTH_JOINER, 4, INVISIBLE},
                   {3, 0x2764, 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x2764, ZERO_WIDTH_JOINER, ZERO_WIDTH_JOINER, 0x2764), {3, 0x2764, 1, TEXT},
                   {3, ZERO_WIDTH_JOINER, 4, INVISIBLE}, {3, ZERO_WIDTH_JOINER, 4, INVISIBLE}, {3, 0x2764, 1, TEXT});
    // A spacing mark between the pictograph and the joiner ends GB11.
    CHECK_CLUSTERS(CODE_POINTS(0x2764, 0x0903, ZERO_WIDTH_JOINER, 0x2764), {6, 0x2764, 1, TEXT},
                   {3, ZERO_WIDTH_JOINER, 4, INVISIBLE}, {3, 0x2764, 1, TEXT});

    // Third exception: tag characters in a cluster that starts with U+1F3F4.
    CHECK_CLUSTERS(CODE_POINTS(FLAG_BASE, 0xE0067, 0xE0062, 0xE0073, 0xE0063, 0xE0074, 0xE007F), {28, FLAG_BASE, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x1F3F3, 0xE0067), {4, 0x1F3F3, 1, TEXT}, {4, 0xE0067, 6, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS('a', 0xE0067, 0xE007F), {1, 'a', 1, TEXT}, {4, 0xE0067, 6, INVISIBLE},
                   {4, 0xE007F, 6, INVISIBLE});

    // Fourth exception: joiners and variation selectors behind a letter of another script.
    CHECK_CLUSTERS(CODE_POINTS(0x0628, ZERO_WIDTH_JOINER, 0x0628), {5, 0x0628, 1, TEXT}, {2, 0x0628, 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x0628, ZERO_WIDTH_NON_JOINER), {5, 0x0628, 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS('a', ZERO_WIDTH_NON_JOINER), {1, 'a', 1, TEXT}, {3, ZERO_WIDTH_NON_JOINER, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x03B1, ZERO_WIDTH_JOINER), {2, 0x03B1, 1, TEXT}, {3, ZERO_WIDTH_JOINER, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x0436, COMBINING_GRAPHEME_JOINER), {2, 0x0436, 1, TEXT},
                   {2, COMBINING_GRAPHEME_JOINER, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x05D0, COMBINING_GRAPHEME_JOINER, 0x05B4), {6, 0x05D0, 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x4E00, 0xE0100), {7, 0x4E00, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x4E00, 0xFE00), {6, 0x4E00, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS('a', 0xE0100), {1, 'a', 1, TEXT}, {4, 0xE0100, 6, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x1820, 0x180B), {6, 0x1820, 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x1820, 0x180E), {3, 0x1820, 1, TEXT}, {3, 0x180E, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x1780, 0x17B4), {6, 0x1780, 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS('a', 0x17B5), {1, 'a', 1, TEXT}, {3, 0x17B5, 4, INVISIBLE});
    // A digit of another script is not a letter, and U+FE0F behind a letter that is not an emoji
    // stays but does not widen the cluster.
    CHECK_CLUSTERS(CODE_POINTS(0x0661, ZERO_WIDTH_JOINER), {2, 0x0661, 1, TEXT}, {3, ZERO_WIDTH_JOINER, 4, INVISIBLE});
    CHECK_CLUSTERS(CODE_POINTS(0x0628, EMOJI_VARIATION_SELECTOR), {5, 0x0628, 1, TEXT});
    // A joiner that stays behind a letter does not make a following pictograph part of the cluster.
    CHECK_CLUSTERS(CODE_POINTS(0x0628, ZERO_WIDTH_JOINER, 0x2764), {5, 0x0628, 1, TEXT}, {3, 0x2764, 1, TEXT});

    // GB9c, with and without the joiners that only stay because the cluster starts with a letter.
    CHECK_CLUSTERS(CODE_POINTS(0x0915, 0x094D, 0x0937, 'x'), {9, 0x0915, 1, TEXT}, {1, 'x', 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x0915, 0x094D, ZERO_WIDTH_JOINER, 0x0937), {12, 0x0915, 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x0915, 0x0937), {3, 0x0915, 1, TEXT}, {3, 0x0937, 1, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x0915, 0x094D, 'a'), {6, 0x0915, 1, TEXT}, {1, 'a', 1, TEXT});

    // Hangul, regional indicators, East Asian width.
    CHECK_CLUSTERS(CODE_POINTS(0x1100, 0x1161, 0x11A8, 0xAC00, 0x11A8, 0xAC01), {9, 0x1100, 2, TEXT}, {6, 0xAC00, 2, TEXT},
                   {3, 0xAC01, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x1F1E9, 0x1F1EA, 0x1F1EB), {8, 0x1F1E9, 2, TEXT}, {4, 0x1F1EB, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x1F1E9, COMBINING_ACUTE, 0x1F1EA, 0x1F1EB), {6, 0x1F1E9, 2, TEXT}, {8, 0x1F1EA, 2, TEXT});
    CHECK_CLUSTERS(CODE_POINTS(0x4E2D, 0xFF21, 0xFF71, 'a', 0x3099), {3, 0x4E2D, 2, TEXT}, {3, 0xFF21, 2, TEXT},
                   {3, 0xFF71, 1, TEXT}, {4, 'a', 2, TEXT});
}

static void test_classes() {
    CHECK(code_point_class(' ') == CodePointClass::Whitespace);
    CHECK(code_point_class('\n') == CodePointClass::Whitespace);
    CHECK(code_point_class(0x00A0) == CodePointClass::Whitespace);
    CHECK(code_point_class(0x3000) == CodePointClass::Whitespace);
    CHECK(code_point_class('a') == CodePointClass::Word);
    CHECK(code_point_class('_') == CodePointClass::Word);
    CHECK(code_point_class('7') == CodePointClass::Word);
    CHECK(code_point_class(COMBINING_ACUTE) == CodePointClass::Word);
    CHECK(code_point_class(0x4E2D) == CodePointClass::Word);
    CHECK(code_point_class('-') == CodePointClass::Punctuation);
    CHECK(code_point_class(0x00) == CodePointClass::Punctuation);
    CHECK(code_point_class(ZERO_WIDTH_JOINER) == CodePointClass::Punctuation);
    CHECK(code_point_class(0x1F600) == CodePointClass::Punctuation);
    CHECK(code_point_class(0xD800) == CodePointClass::Punctuation);
    CHECK(code_point_class(0xDFFF) == CodePointClass::Punctuation);
    CHECK(code_point_class(0x110000) == CodePointClass::Punctuation);
    CHECK(code_point_class(0x7FFFFFFF) == CodePointClass::Punctuation);
    CHECK(code_point_class(INVALID_CODE_POINT) == CodePointClass::Punctuation);

    CHECK(cluster_class(Cluster{1, '\t', 0, ClusterKind::TabCharacter}) == CodePointClass::Whitespace);
    // A control code is Punctuation as a cluster even where its code point is White_Space.
    CHECK(cluster_class(Cluster{1, '\n', 2, ClusterKind::ControlCode}) == CodePointClass::Punctuation);
    CHECK(cluster_class(Cluster{2, 0x85, 4, ClusterKind::ControlCode}) == CodePointClass::Punctuation);
    // The value of an invalid byte is not a code point: 0xE9 must not be taken for the letter U+00E9.
    CHECK(code_point_class(0xE9) == CodePointClass::Word);
    CHECK(cluster_class(Cluster{1, 0xE9, 2, ClusterKind::InvalidByte}) == CodePointClass::Punctuation);
    CHECK(cluster_class(Cluster{2, 0x00A0, 4, ClusterKind::Invisible}) == CodePointClass::Whitespace);
    CHECK(cluster_class(Cluster{3, ZERO_WIDTH_JOINER, 4, ClusterKind::Invisible}) == CodePointClass::Punctuation);
    CHECK(cluster_class(Cluster{3, 'e', 1, ClusterKind::Text}) == CodePointClass::Word);
    CHECK(cluster_class(Cluster{1, ' ', 1, ClusterKind::Text}) == CodePointClass::Whitespace);
    CHECK(cluster_class(Cluster{1, '+', 1, ClusterKind::Text}) == CodePointClass::Punctuation);
}

// Every code point as a text of its own, and every value code_point_class accepts, against ICU.
static void test_every_code_point_alone() {
    if (!oracle_has_table_version) return;
    uint64_t cluster_mismatch_count = 0;
    uint64_t class_mismatch_count = 0;
    for (uint32_t code_point = 0; code_point < CODE_POINT_COUNT; code_point += 1) {
        const OracleProperties *properties = oracle_get(code_point);
        if (code_point_class(code_point) != properties->code_point_class) class_mismatch_count += 1;
        if (properties->utf8_size == 0) continue;

        scratch_text.count = 0;
        text_append_code_point(&scratch_text, code_point);
        String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
        Cluster cluster = cluster_next(text.data, text.size);
        Cluster expected = {properties->utf8_size, code_point, 0, ClusterKind::Text};
        if (code_point == '\t') {
            expected.kind = ClusterKind::TabCharacter;
        } else if (properties->is_control_code) {
            expected.kind = ClusterKind::ControlCode;
            expected.cell_count = code_point < 0x80 ? 2 : 4;
        } else if (properties->is_invisible) {
            expected.kind = ClusterKind::Invisible;
            expected.cell_count = code_point <= 0xFFFF ? 4 : 6;
        } else {
            expected.cell_count = properties->is_wide || properties->cluster_break == U_GCB_REGIONAL_INDICATOR ? 2 : 1;
        }
        if (!clusters_are_equal(cluster, expected)) cluster_mismatch_count += 1;

        CodePointClass expected_class = properties->code_point_class;
        if (expected.kind == ClusterKind::TabCharacter) expected_class = CodePointClass::Whitespace;
        if (expected.kind == ClusterKind::ControlCode) expected_class = CodePointClass::Punctuation;
        if (cluster_class(cluster) != expected_class) class_mismatch_count += 1;
    }
    uint64_t random_state = 5;
    for (uint32_t round = 0; round < 100000; round += 1) {
        uint32_t value = (uint32_t)random_next(&random_state);
        if (value < CODE_POINT_COUNT) continue;
        if (code_point_class(value) != CodePointClass::Punctuation) class_mismatch_count += 1;
    }
    CHECK(cluster_mismatch_count == 0);
    CHECK(class_mismatch_count == 0);
}

// Every code point next to the neighbours that tell the break classes and the flags of its table
// record apart, against the reference: it is the code point where SUBJECT stands, and the contexts
// of one code point are separated by line feeds.
static void test_every_code_point_in_context() {
    if (!oracle_has_table_version) return;
    constexpr uint32_t SUBJECT = UINT32_MAX;
    constexpr uint32_t PREPEND = 0x0600;
    constexpr uint32_t SPACING_MARK = 0x0903;
    constexpr uint32_t HANGUL_L = 0x1100;
    constexpr uint32_t HANGUL_V = 0x1161;
    constexpr uint32_t HANGUL_T = 0x11A8;
    constexpr uint32_t REGIONAL_INDICATOR = 0x1F1E6;
    constexpr uint32_t PICTOGRAPH = 0x2764;
    constexpr uint32_t CONSONANT = 0x0915;
    constexpr uint32_t LINKER = 0x094D;
    constexpr uint32_t HAN = 0x4E00;
    static const uint32_t CONTEXTS[] = {
        SUBJECT,
        'a',
        '\n',
        'a',
        SUBJECT,
        'a',
        '\n',
        SUBJECT,
        SUBJECT,
        SUBJECT,
        '\n',
        PREPEND,
        SUBJECT,
        '\n',
        SUBJECT,
        COMBINING_ACUTE,
        SPACING_MARK,
        '\n',
        HANGUL_L,
        SUBJECT,
        '\n',
        HANGUL_V,
        SUBJECT,
        '\n',
        HANGUL_T,
        SUBJECT,
        '\n',
        SUBJECT,
        HANGUL_L,
        '\n',
        SUBJECT,
        HANGUL_V,
        '\n',
        SUBJECT,
        HANGUL_T,
        '\n',
        REGIONAL_INDICATOR,
        SUBJECT,
        REGIONAL_INDICATOR,
        '\n',
        SUBJECT,
        REGIONAL_INDICATOR,
        REGIONAL_INDICATOR,
        '\n',
        PICTOGRAPH,
        ZERO_WIDTH_JOINER,
        SUBJECT,
        '\n',
        SUBJECT,
        ZERO_WIDTH_JOINER,
        PICTOGRAPH,
        '\n',
        PICTOGRAPH,
        SUBJECT,
        ZERO_WIDTH_JOINER,
        PICTOGRAPH,
        '\n',
        PICTOGRAPH,
        SUBJECT,
        PICTOGRAPH,
        '\n',
        CONSONANT,
        LINKER,
        SUBJECT,
        '\n',
        SUBJECT,
        LINKER,
        CONSONANT,
        '\n',
        CONSONANT,
        SUBJECT,
        CONSONANT,
        '\n',
        CONSONANT,
        LINKER,
        SUBJECT,
        CONSONANT,
        '\n',
        CONSONANT,
        SUBJECT,
        LINKER,
        CONSONANT,
        '\n',
        SUBJECT,
        EMOJI_VARIATION_SELECTOR,
        '\n',
        SUBJECT,
        TEXT_VARIATION_SELECTOR,
        '\n',
        SUBJECT,
        ZERO_WIDTH_NON_JOINER,
        '\n',
        SUBJECT,
        ZERO_WIDTH_JOINER,
        '\n',
        SUBJECT,
        TAG_FIRST,
        TAG_LAST,
        '\n',
        '#',
        SUBJECT,
        '\n',
        HAN,
        SUBJECT,
        HAN,
        '\n',
        FLAG_BASE,
        SUBJECT,
        TAG_LAST,
        '\n',
    };
    uint64_t stride = round_divisor > 1 ? round_divisor * 2 + 1 : 1;
    uint64_t mismatch_count = 0;
    for (uint32_t code_point = 0; code_point < CODE_POINT_COUNT; code_point += 1) {
        if (oracle_get(code_point)->utf8_size == 0) continue;
        // Above the two planes in which nearly everything interesting lives, the slow configurations
        // take a sample, but all of the tag and variation selector block.
        bool is_dense = code_point < 0x20000 || (code_point >= 0xE0000 && code_point < 0xE1000);
        if (!is_dense && code_point % stride != 0) continue;
        scratch_text.count = 0;
        for (uint32_t index = 0; index < sizeof(CONTEXTS) / sizeof(uint32_t); index += 1) {
            text_append_code_point(&scratch_text, CONTEXTS[index] == SUBJECT ? code_point : CONTEXTS[index]);
        }
        String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
        if (!clusters_match_reference(text)) {
            mismatch_count += 1;
            text_report("test_every_code_point_in_context", 0, code_point, text);
        }
    }
    CHECK(mismatch_count == 0);
}

// The two oracles against each other: the rules as the annex states them, applied to ICU's
// properties, must cut every text where ICU's own grapheme cluster matching cuts it. The texts are
// those of the other randomized tests; that every group of the alphabet stands directly in front of
// every group in them is checked here.
static void test_reference_against_icu() {
    if (!oracle_has_table_version) return;
    URegularExpression *expression = icu_cluster_expression_open();
    CHECK(expression != nullptr);
    if (expression == nullptr) return;
    constexpr uint64_t SEED = 17;
    uint64_t random_state = SEED;
    uint64_t round_count = scaled_round_count(400000);
    uint64_t mismatch_count = 0;
    Array<uint8_t> pair_is_covered = array_create<uint8_t>(ALPHABET_GROUP_LIMIT * ALPHABET_GROUP_LIMIT);
    array_append(&pair_is_covered, pair_is_covered.capacity);
    for (uint64_t round = 0; round < round_count; round += 1) {
        alphabet_write_text(&random_state, &scratch_text, 400);
        String text = array_string(&scratch_text);
        items_decode(text, &scratch_items);
        const ReferenceItem *items = scratch_items.items;
        uint32_t item_count = (uint32_t)scratch_items.count;
        uint8_t *is_boundary = scratch_oracle_flags.items;
        bool is_matching = icu_find_boundaries(expression, items, item_count, is_boundary);
        uint32_t previous_group = alphabet_find_group(items[0].code_point);
        for (uint32_t index = 1; index < item_count && is_matching; index += 1) {
            if (reference_is_boundary(items, index) != (is_boundary[index] != 0)) is_matching = false;
            uint32_t group = alphabet_find_group(items[index].code_point);
            pair_is_covered.items[previous_group * ALPHABET_GROUP_LIMIT + group] = 1;
            previous_group = group;
        }
        if (!is_matching) {
            mismatch_count += 1;
            text_report("test_reference_against_icu", SEED, round, text);
        }
    }
    CHECK(mismatch_count == 0);

    uint32_t covered_pair_count = 0;
    for (uint64_t index = 0; index < pair_is_covered.count; index += 1) {
        covered_pair_count += pair_is_covered.items[index];
    }
    CHECK(covered_pair_count == alphabet.group_count * alphabet.group_count);
    array_destroy(&pair_is_covered);
    uregex_close(expression);
}

// cluster_next against ICU directly, without the reference in between. The deviations of the header
// from UAX #29 only add boundaries, and the first one they add inside a cluster of ICU touches a
// control code or an Invisible code point (those behind it follow from the rules starting anew
// there), so a cluster of ICU without such a code point must come out unchanged. Texts in which a
// cluster of ICU exceeds the size limit are left to the reference.
static void test_clusters_against_icu() {
    if (!oracle_has_table_version) return;
    URegularExpression *expression = icu_cluster_expression_open();
    CHECK(expression != nullptr);
    if (expression == nullptr) return;
    constexpr uint64_t SEED = 23;
    uint64_t random_state = SEED;
    uint64_t round_count = scaled_round_count(400000);
    uint64_t mismatch_count = 0;
    uint64_t compared_count = 0;
    for (uint64_t round = 0; round < round_count; round += 1) {
        alphabet_write_text(&random_state, &scratch_text, 400);
        String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
        items_decode(text, &scratch_items);
        const ReferenceItem *items = scratch_items.items;
        uint32_t item_count = (uint32_t)scratch_items.count;
        uint8_t *icu_is_boundary = scratch_oracle_flags.items;
        bool is_matching = icu_find_boundaries(expression, items, item_count, icu_is_boundary);

        bool is_within_limit = true;
        uint32_t icu_cluster_size = 0;
        for (uint32_t index = 0; index < item_count; index += 1) {
            if (icu_is_boundary[index]) icu_cluster_size = 0;
            icu_cluster_size += items[index].size;
            if (icu_cluster_size > CLUSTER_SIZE_LIMIT) is_within_limit = false;
        }
        if (is_matching && !is_within_limit) continue;
        compared_count += 1;

        uint8_t *is_boundary = scratch_boundary_flags.items;
        memset(is_boundary, 0, item_count + 1);
        uint64_t offset = 0;
        uint32_t item_index = 0;
        while (offset < text.size && is_matching) {
            is_boundary[item_index] = 1;
            uint64_t end_offset = offset + cluster_next(text.data + offset, text.size - offset).size;
            while (offset < end_offset && item_index < item_count) {
                offset += items[item_index].size;
                item_index += 1;
            }
            if (offset != end_offset) is_matching = false;
        }
        bool has_added_boundary = false;
        for (uint32_t index = 1; index < item_count && is_matching; index += 1) {
            if (icu_is_boundary[index]) {
                has_added_boundary = false;
                if (!is_boundary[index]) is_matching = false;
            } else if (is_boundary[index] && !has_added_boundary) {
                has_added_boundary = true;
                const OracleProperties *previous = oracle_get(items[index - 1].code_point);
                const OracleProperties *current = oracle_get(items[index].code_point);
                bool is_previous_deviating = previous->is_control_code || previous->is_invisible;
                bool is_current_deviating = current->is_control_code || current->is_invisible;
                if (!is_previous_deviating && !is_current_deviating) is_matching = false;
            }
        }
        if (!is_matching) {
            mismatch_count += 1;
            text_report("test_clusters_against_icu", SEED, round, text);
        }
    }
    CHECK(mismatch_count == 0);
    CHECK(compared_count > round_count / 2);
    uregex_close(expression);
}

// cluster_next against the reference: sizes, first code points, cell counts and kinds of every
// cluster of random texts, a third of them damaged into invalid UTF-8.
static void test_clusters_against_reference() {
    constexpr uint64_t SEED = 31;
    uint64_t random_state = SEED;
    uint64_t round_count = scaled_round_count(1200000);
    uint64_t mismatch_count = 0;
    for (uint64_t round = 0; round < round_count; round += 1) {
        alphabet_write_text(&random_state, &scratch_text, 400);
        if (round % 3 == 0) text_corrupt(&random_state, &scratch_text);
        String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
        bool is_matching = clusters_follow_steps(text);
        if (oracle_has_table_version && !clusters_match_reference(text)) is_matching = false;
        if (!clusters_need_no_more_bytes(array_string(&scratch_text))) is_matching = false;
        if (!is_matching) {
            mismatch_count += 1;
            text_report("test_clusters_against_reference", SEED, round, array_string(&scratch_text));
        }
    }
    CHECK(mismatch_count == 0);
}

// Whether the clusters of `code_points` are those of the reference and both cluster_start functions
// agree with them at every offset.
static bool code_points_match_reference(const uint32_t *code_points, uint64_t code_point_count) {
    scratch_text.count = 0;
    text_append_code_points(&scratch_text, code_points, code_point_count);
    String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
    if (!clusters_follow_steps(text)) return false;
    if (oracle_has_table_version && !clusters_match_reference(text)) return false;
    return cluster_starts_count_mismatches(array_string(&scratch_text), 1) == 0;
}

// What the random texts reach only by chance: every text of two code points of the alphabet, and
// every text of three of the code points that stand for one combination of the properties the
// cluster rules and the exceptions for Invisible code points look at.
static void test_every_short_text() {
    constexpr uint32_t REPRESENTATIVE_LIMIT = 64;
    uint32_t representatives[REPRESENTATIVE_LIMIT] = {};
    uint64_t representative_keys[REPRESENTATIVE_LIMIT] = {};
    uint32_t representative_count = 0;
    for (uint32_t index = 0; index < alphabet.code_point_count; index += 1) {
        uint32_t code_point = alphabet.code_points[index];
        const OracleProperties *properties = oracle_get(code_point);
        uint64_t key = alphabet_group_key(code_point) | (uint64_t)properties->is_emoji << 32 |
                       (uint64_t)properties->is_other_script_letter << 33 | (uint64_t)properties->is_control_code << 34;
        bool is_known = false;
        for (uint32_t known = 0; known < representative_count; known += 1) {
            if (representative_keys[known] == key) is_known = true;
        }
        if (is_known) continue;
        ASSERT(representative_count < REPRESENTATIVE_LIMIT);
        representatives[representative_count] = code_point;
        representative_keys[representative_count] = key;
        representative_count += 1;
    }
    CHECK(representative_count >= alphabet.group_count);

    uint64_t mismatch_count = 0;
    for (uint32_t first = 0; first < alphabet.code_point_count; first += 1) {
        for (uint32_t second = 0; second < alphabet.code_point_count; second += 1) {
            const uint32_t pair[] = {alphabet.code_points[first], alphabet.code_points[second]};
            if (code_points_match_reference(pair, 2)) continue;
            mismatch_count += 1;
            text_report("test_every_short_text, pairs", 0, first * alphabet.code_point_count + second,
                        array_string(&scratch_text));
        }
    }
    for (uint32_t first = 0; first < representative_count; first += 1) {
        for (uint32_t second = 0; second < representative_count; second += 1) {
            for (uint32_t third = 0; third < representative_count; third += 1) {
                const uint32_t triple[] = {representatives[first], representatives[second], representatives[third]};
                if (code_points_match_reference(triple, 3)) continue;
                mismatch_count += 1;
                text_report("test_every_short_text, triples", 0,
                            (first * representative_count + second) * representative_count + third,
                            array_string(&scratch_text));
            }
        }
    }
    CHECK(mismatch_count == 0);
}

// Both cluster_start functions at every offset of random texts, including offsets inside UTF-8
// sequences and inside invalid ones.
static void test_cluster_starts_of_random_text() {
    constexpr uint64_t SEED = 43;
    uint64_t random_state = SEED;
    uint64_t round_count = scaled_round_count(150000);
    uint64_t mismatch_count = 0;
    for (uint64_t round = 0; round < round_count; round += 1) {
        alphabet_write_text(&random_state, &scratch_text, 400);
        if (round % 3 == 0) text_corrupt(&random_state, &scratch_text);
        uint64_t round_mismatch_count = cluster_starts_count_mismatches(array_string(&scratch_text), 1);
        if (round_mismatch_count != 0) {
            mismatch_count += round_mismatch_count;
            text_report("test_cluster_starts_of_random_text", SEED, round, array_string(&scratch_text));
        }
    }
    CHECK(mismatch_count == 0);

    CHECK(cluster_start_at_or_before(String{nullptr, 0}, 0) == 0);
    String empty_at_end = fenced_memory_place_at_end(&fence, String{nullptr, 0});
    CHECK(cluster_start_at_or_before(empty_at_end, 0) == 0);
}

struct ExpectedRun {
    uint32_t cluster_size;
    uint64_t cluster_count;
    uint8_t cell_count;
    ClusterKind kind;
};

// Whether the clusters of `text` are those of `runs`, each run a number of clusters of one size,
// cell count and kind, and the cluster_start functions agree with them at the offsets that
// cluster_starts_count_mismatches asks with `stride`.
static bool text_has_runs(String text, const ExpectedRun *runs, uint64_t run_count, uint64_t stride) {
    String placed = fenced_memory_place_at_end(&fence, text);
    uint64_t offset = 0;
    for (uint64_t run = 0; run < run_count; run += 1) {
        for (uint64_t index = 0; index < runs[run].cluster_count; index += 1) {
            if (offset >= placed.size) return false;
            Cluster cluster = cluster_next(placed.data + offset, placed.size - offset);
            if (cluster.size != runs[run].cluster_size || cluster.cell_count != runs[run].cell_count) return false;
            if (cluster.kind != runs[run].kind) return false;
            offset += cluster.size;
        }
    }
    if (offset != placed.size) return false;
    if (oracle_has_table_version && !clusters_match_reference(placed)) return false;
    if (!clusters_follow_steps(placed) || !clusters_need_no_more_bytes(text)) return false;
    return cluster_starts_count_mismatches(text, stride) == 0;
}

static void test_combining_mark_megabyte() {
    constexpr uint64_t MARK_COUNT = 1 << 19;
    scratch_text.count = 0;
    text_append_code_point(&scratch_text, 'a');
    text_append_repeated(&scratch_text, COMBINING_ACUTE, MARK_COUNT);
    String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));

    // The letter takes 31 marks; from there on every cluster is 32 marks, whatever follows.
    TestTimes start_times = test_times_now();
    uint64_t cluster_count = 0;
    uint64_t wrong_cluster_count = 0;
    uint64_t offset = 0;
    while (offset < text.size) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        uint32_t expected_size = offset == 0 ? 63 : (uint32_t)minimum<uint64_t>(64, text.size - offset);
        uint32_t expected_code_point = offset == 0 ? 'a' : COMBINING_ACUTE;
        if (cluster.size != expected_size || cluster.code_point != expected_code_point || cluster.cell_count != 1 ||
            cluster.kind != ClusterKind::Text) {
            wrong_cluster_count += 1;
        }
        offset += maximum<uint32_t>(cluster.size, 1);
        cluster_count += 1;
    }
    TestTimes elapsed_times = test_times_since(start_times);
    uint64_t elapsed_nanoseconds = elapsed_times.clock_nanoseconds;
    CHECK(wrong_cluster_count == 0);
    CHECK(cluster_count == 1 + (text.size - 63 + 63) / 64);
    double nanoseconds_per_byte = (double)elapsed_nanoseconds / (double)text.size;
    printf("text_unicode: a megabyte of combining marks: cluster_next takes %.2f ns per byte\n", nanoseconds_per_byte);
    CHECK((double)elapsed_times.thread_nanoseconds / (double)text.size < CLUSTER_NEXT_NANOSECONDS_PER_BYTE_BOUND);

    // Both functions have to walk back to the letter to know where the clusters of the run start.
    static const uint64_t OFFSETS[] = {0,   1,   2,   62,   63,    64,    65,     126,    127,    128,
                                       190, 191, 192, 4096, 65535, 65536, 524287, 524288, 1000000};
    uint64_t mismatch_count = 0;
    uint64_t start_nanoseconds = time_now_nanoseconds();
    for (uint64_t index = 0; index < sizeof(OFFSETS) / sizeof(uint64_t) + 130; index += 1) {
        uint64_t asked_offset = index < 130 ? text.size - index : OFFSETS[index - 130];
        if (round_divisor > 1 && index >= 8 && index < 130) continue;
        uint64_t expected_at_or_before = asked_offset < 63 ? 0 : 63 + (asked_offset - 63) / 64 * 64;
        if (asked_offset == text.size) expected_at_or_before = text.size;
        if (cluster_start_at_or_before(text, asked_offset) != expected_at_or_before) mismatch_count += 1;
        if (asked_offset == 0) continue;
        uint64_t expected_before = asked_offset - 1 < 63 ? 0 : 63 + (asked_offset - 1 - 63) / 64 * 64;
        if (cluster_start_before(text, asked_offset) != expected_before) mismatch_count += 1;
    }
    elapsed_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    CHECK(mismatch_count == 0);
    printf("text_unicode: a megabyte of combining marks: the cluster_start checks took %.1f ms\n",
           (double)elapsed_nanoseconds / 1e6);
    CHECK(clusters_need_no_more_bytes(array_string(&scratch_text)));

    // Marks of three and of four bytes do not fill a cluster to the limit.
    constexpr uint32_t MARK_OF_3_BYTES = 0x20D7;
    constexpr uint32_t MARK_OF_4_BYTES = 0x1D167;
    constexpr ClusterKind TEXT = ClusterKind::Text;
    scratch_text.count = 0;
    text_append_code_point(&scratch_text, 'a');
    text_append_repeated(&scratch_text, MARK_OF_3_BYTES, 21 + 21 * 100 + 5);
    const ExpectedRun runs_of_3[] = {{64, 1, 1, TEXT}, {63, 100, 1, TEXT}, {15, 1, 1, TEXT}};
    CHECK(text_has_runs(array_string(&scratch_text), runs_of_3, 3, SAMPLE_STRIDE));

    scratch_text.count = 0;
    text_append_code_point(&scratch_text, 'a');
    text_append_repeated(&scratch_text, MARK_OF_4_BYTES, 15 + 16 * 100 + 16);
    const ExpectedRun runs_of_4[] = {{61, 1, 1, TEXT}, {64, 101, 1, TEXT}};
    CHECK(text_has_runs(array_string(&scratch_text), runs_of_4, 2, SAMPLE_STRIDE));

    // A two-byte letter in front shifts every boundary of the run by one byte.
    scratch_text.count = 0;
    text_append_code_point(&scratch_text, 0x00E9);
    text_append_repeated(&scratch_text, COMBINING_ACUTE, 31 + 32 * 50 + 1);
    const ExpectedRun runs_of_2[] = {{64, 51, 1, TEXT}, {2, 1, 1, TEXT}};
    CHECK(text_has_runs(array_string(&scratch_text), runs_of_2, 2, SAMPLE_STRIDE));
}

static void test_regional_indicator_runs() {
    constexpr uint32_t REGIONAL_INDICATOR = 0x1F1E6;
    constexpr uint32_t PREPEND = 0x0600;
    constexpr ClusterKind TEXT = ClusterKind::Text;
    static const uint64_t RUN_SIZES[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 17, 31, 32, 33, 1000, 1001, 2047, 2048};
    for (uint64_t index = 0; index < sizeof(RUN_SIZES) / sizeof(uint64_t); index += 1) {
        uint64_t indicator_count = RUN_SIZES[index];
        scratch_text.count = 0;
        for (uint64_t indicator = 0; indicator < indicator_count; indicator += 1) {
            text_append_code_point(&scratch_text, REGIONAL_INDICATOR + (uint32_t)(indicator % 26));
        }
        const ExpectedRun pairs[] = {{8, indicator_count / 2, 2, TEXT}, {4, indicator_count % 2, 2, TEXT}};
        CHECK(text_has_runs(array_string(&scratch_text), pairs, 2, SAMPLE_STRIDE));

        // Behind a letter the pairs are counted from the first indicator.
        *array_insert(&scratch_text, 0) = 'x';
        const ExpectedRun pairs_behind_letter[] = {{1, 1, 1, TEXT}, pairs[0], pairs[1]};
        CHECK(text_has_runs(array_string(&scratch_text), pairs_behind_letter, 3, SAMPLE_STRIDE));

        // A Prepend takes the first pair, or the only indicator, into its cluster. That cluster does
        // not start with a regional indicator and has no wide code point, so it is one cell.
        scratch_text.items[0] = 0xD8;
        *array_insert(&scratch_text, 1) = 0x80;
        uint64_t taken_count = minimum<uint64_t>(indicator_count, 2);
        uint64_t left_count = indicator_count - taken_count;
        const ExpectedRun pairs_behind_prepend[] = {
            {(uint32_t)(2 + 4 * taken_count), 1, 1, TEXT}, {8, left_count / 2, 2, TEXT}, {4, left_count % 2, 2, TEXT}};
        CHECK(text_has_runs(array_string(&scratch_text), pairs_behind_prepend, 3, SAMPLE_STRIDE));
    }

    // 29 Prepend fill 58 bytes: the cluster has room for one indicator but not for its partner, so
    // the pairs of the rest are counted from the second indicator.
    scratch_text.count = 0;
    text_append_repeated(&scratch_text, PREPEND, 29);
    text_append_repeated(&scratch_text, REGIONAL_INDICATOR, 6);
    const ExpectedRun shifted_pairs[] = {{62, 1, 1, TEXT}, {8, 2, 2, TEXT}, {4, 1, 2, TEXT}};
    CHECK(text_has_runs(array_string(&scratch_text), shifted_pairs, 3, 1));

    scratch_text.count = 0;
    text_append_repeated(&scratch_text, PREPEND, 28);
    text_append_repeated(&scratch_text, REGIONAL_INDICATOR, 6);
    const ExpectedRun whole_pairs[] = {{64, 1, 1, TEXT}, {8, 2, 2, TEXT}};
    CHECK(text_has_runs(array_string(&scratch_text), whole_pairs, 2, 1));
}

static void test_zero_width_joiner_chains() {
    constexpr uint32_t WIDE_PICTOGRAPH = 0x1F469;
    constexpr uint32_t NARROW_PICTOGRAPH = 0x2764;
    constexpr ClusterKind TEXT = ClusterKind::Text;
    constexpr ClusterKind INVISIBLE = ClusterKind::Invisible;

    // Pictographs of four bytes: nine of them and eight joiners are 60 bytes. The ninth joiner would
    // fit but the pictograph behind it would not, so that joiner stands alone and the pictograph
    // starts the next chain.
    static const uint64_t CHAIN_SIZES[] = {1, 2, 3, 8, 9, 10, 11, 17, 18, 19, 27, 28, 1000};
    Array<ExpectedRun> runs = array_create<ExpectedRun>(256);
    for (uint64_t index = 0; index < sizeof(CHAIN_SIZES) / sizeof(uint64_t); index += 1) {
        uint64_t pictograph_count = CHAIN_SIZES[index];
        scratch_text.count = 0;
        for (uint64_t pictograph = 0; pictograph < pictograph_count; pictograph += 1) {
            if (pictograph > 0) text_append_code_point(&scratch_text, ZERO_WIDTH_JOINER);
            text_append_code_point(&scratch_text, WIDE_PICTOGRAPH);
        }
        uint64_t last_count = (pictograph_count - 1) % 9 + 1;
        runs.count = 0;
        for (uint64_t group = 0; group < (pictograph_count - last_count) / 9; group += 1) {
            *array_append(&runs) = {60, 1, 2, TEXT};
            *array_append(&runs) = {3, 1, 4, INVISIBLE};
        }
        *array_append(&runs) = {(uint32_t)(last_count * 7 - 3), 1, 2, TEXT};
        CHECK(text_has_runs(array_string(&scratch_text), runs.items, runs.count, SAMPLE_STRIDE));

        // A joiner at the end of the text has no pictograph behind it.
        text_append_code_point(&scratch_text, ZERO_WIDTH_JOINER);
        *array_append(&runs) = {3, 1, 4, INVISIBLE};
        CHECK(text_has_runs(array_string(&scratch_text), runs.items, runs.count, SAMPLE_STRIDE));
    }

    // Pictographs of three bytes: eleven of them and ten joiners are 63 bytes, the next joiner does
    // not fit and is left over as a cluster of its own.
    scratch_text.count = 0;
    for (uint64_t pictograph = 0; pictograph < 11 * 40 + 3; pictograph += 1) {
        if (pictograph > 0) text_append_code_point(&scratch_text, ZERO_WIDTH_JOINER);
        text_append_code_point(&scratch_text, NARROW_PICTOGRAPH);
    }
    runs.count = 0;
    for (uint64_t group = 0; group < 40; group += 1) {
        *array_append(&runs) = {63, 1, 2, TEXT};
        *array_append(&runs) = {3, 1, 4, INVISIBLE};
    }
    *array_append(&runs) = {15, 1, 2, TEXT};
    CHECK(text_has_runs(array_string(&scratch_text), runs.items, runs.count, SAMPLE_STRIDE));
    array_destroy(&runs);

    // Joiners alone, and joiners behind a letter of another script: twenty stay with the letter,
    // the rest stand alone.
    scratch_text.count = 0;
    text_append_repeated(&scratch_text, ZERO_WIDTH_JOINER, 2000);
    const ExpectedRun joiners[] = {{3, 2000, 4, INVISIBLE}};
    CHECK(text_has_runs(array_string(&scratch_text), joiners, 1, SAMPLE_STRIDE));

    scratch_text.count = 0;
    text_append_code_point(&scratch_text, 0x0628);
    text_append_repeated(&scratch_text, ZERO_WIDTH_JOINER, 2000);
    const ExpectedRun joiners_behind_letter[] = {{62, 1, 1, TEXT}, {3, 1980, 4, INVISIBLE}};
    CHECK(text_has_runs(array_string(&scratch_text), joiners_behind_letter, 2, SAMPLE_STRIDE));

    // Marks between pictograph and joiner belong to GB11; two joiners in a row end it.
    static const uint32_t FAMILY[] = {0x1F468, 0x1F3FB, ZERO_WIDTH_JOINER, 0x1F469, 0x1F3FC, ZERO_WIDTH_JOINER,
                                      0x1F467, 0x1F3FD, ZERO_WIDTH_JOINER, 0x1F466, 0x1F3FE};
    scratch_text.count = 0;
    text_append_code_points(&scratch_text, FAMILY, sizeof(FAMILY) / sizeof(uint32_t));
    const ExpectedRun family[] = {{41, 1, 2, TEXT}};
    CHECK(text_has_runs(array_string(&scratch_text), family, 1, 1));
}

// Every kind of invalid UTF-8, alone and between valid neighbours: each invalid byte must be one
// InvalidByte cluster, and no cluster may reach across it.
static void test_invalid_utf8() {
    static const uint8_t TAILS[] = {0x00, 'a',  0x7F, 0x80, 0x8F, 0x90, 0x9F, 0xA0,
                                    0xBF, 0xC0, 0xC2, 0xE0, 0xED, 0xF0, 0xF4, 0xFF};
    constexpr uint64_t TAIL_COUNT = sizeof(TAILS);
    uint64_t mismatch_count = 0;
    uint8_t bytes[8] = {};
    for (uint32_t first = 0x80; first < 0x100; first += 1) {
        bytes[0] = (uint8_t)first;
        for (uint32_t second = 0; second < 0x100; second += 1) {
            bytes[1] = (uint8_t)second;
            for (uint64_t third = 0; third < TAIL_COUNT; third += 1) {
                bytes[2] = TAILS[third];
                for (uint64_t fourth = 0; fourth < TAIL_COUNT; fourth += 1) {
                    bytes[3] = TAILS[fourth];
                    // A mark and a letter behind: the mark must not join an invalid byte.
                    bytes[4] = 0xCC;
                    bytes[5] = 0x81;
                    bytes[6] = 'x';
                    // Every pair of bytes is tried alone; of the tails behind a pair, the slow
                    // configurations take a sample.
                    bool is_sampled = (second + 5 * third + 3 * fourth) % round_divisor == 0;
                    for (uint64_t size = 1; size <= 7; size += 1) {
                        if (size == 5) continue;
                        if ((third > 0 && size < 3) || (fourth > 0 && size < 4)) continue;
                        if (size > 2 && !is_sampled) continue;
                        String text = fenced_memory_place_at_end(&fence, String{bytes, size});
                        bool is_matching = clusters_follow_steps(text);
                        if (oracle_has_table_version && !clusters_match_reference(text)) is_matching = false;
                        bool is_asked_for_starts = size == 7 && third == fourth;
                        if (is_asked_for_starts && cluster_starts_count_mismatches(String{bytes, size}, 1) != 0) {
                            is_matching = false;
                        }
                        if (!is_matching) {
                            mismatch_count += 1;
                            text_report("test_invalid_utf8", 0, first * 256 + second, String{bytes, size});
                        }
                    }
                }
            }
        }
    }
    CHECK(mismatch_count == 0);

    // Every byte from 0x80 on as the whole text, where none of them is valid, and behind a letter
    // that would take a mark.
    for (uint32_t byte = 0x80; byte < 0x100; byte += 1) {
        const uint8_t alone[] = {(uint8_t)byte};
        String text = fenced_memory_place_at_end(&fence, String{alone, 1});
        Cluster cluster = cluster_next(text.data, text.size);
        CHECK(clusters_are_equal(cluster, Cluster{1, byte, 2, ClusterKind::InvalidByte}));
        const uint8_t behind_letter[] = {'e', (uint8_t)byte};
        text = fenced_memory_place_at_end(&fence, String{behind_letter, 2});
        cluster = cluster_next(text.data, text.size);
        CHECK(cluster.kind == ClusterKind::Text && cluster.size == 1);
        CHECK(cluster_start_before(text, 2) == 1 && cluster_start_at_or_before(text, 1) == 1);
    }

    // Long runs of bytes that each look like the start or the inside of something.
    static const uint8_t RUN_BYTES[] = {0x80, 0xBF, 0xC2, 0xE0, 0xE2, 0xED, 0xF0, 0xF4, 0xFF};
    for (uint64_t index = 0; index < sizeof(RUN_BYTES); index += 1) {
        scratch_text.count = 0;
        memset(array_append(&scratch_text, SEGMENT_SIZE), RUN_BYTES[index], SEGMENT_SIZE);
        const ExpectedRun run[] = {{1, SEGMENT_SIZE, 2, ClusterKind::InvalidByte}};
        CHECK(text_has_runs(array_string(&scratch_text), run, 1, 1));
    }
}

// Texts that end in the middle of a sequence: every prefix of sequences that only make one
// cluster when they are complete, cut at every byte.
static void test_truncated_sequences() {
    static const uint32_t SEQUENCES[][12] = {
        {0x1F468, ZERO_WIDTH_JOINER, 0x1F469, ZERO_WIDTH_JOINER, 0x1F467, ZERO_WIDTH_JOINER, 0x1F466},
        {0x1F3F3, EMOJI_VARIATION_SELECTOR, ZERO_WIDTH_JOINER, 0x1F308},
        {0x2764, EMOJI_VARIATION_SELECTOR, ZERO_WIDTH_JOINER, 0x1F525},
        {0x1F44B, 0x1F3FD, ZERO_WIDTH_JOINER, 0x2764, EMOJI_VARIATION_SELECTOR},
        {0x1F1E9, 0x1F1EA, 0x1F1EB, 0x1F1F7},
        {FLAG_BASE, 0xE0067, 0xE0062, 0xE0065, 0xE006E, 0xE0067, 0xE007F},
        {'#', EMOJI_VARIATION_SELECTOR, 0x20E3},
        {0x0915, 0x094D, 0x0937, 0x094D, ZERO_WIDTH_JOINER, 0x0924, 0x093F},
        {0x1100, 0x1161, 0x11A8, 0x11A8},
        {'e', COMBINING_ACUTE, 0x0323, 0x20D7, 0x1D167},
        {0x4E00, 0xE0100, 0x3099},
        {0x0600, 0x0600, 0x0661, 0x0301},
        {0x0628, ZERO_WIDTH_JOINER, 0x0644, ZERO_WIDTH_NON_JOINER, 0x0627},
        {0x00E9, 0x00A0, 0x0085, 0x2028, 0x10FFFF},
    };
    uint64_t mismatch_count = 0;
    for (uint64_t sequence_index = 0; sequence_index < sizeof(SEQUENCES) / sizeof(SEQUENCES[0]); sequence_index += 1) {
        const uint32_t *sequence = SEQUENCES[sequence_index];
        scratch_text.count = 0;
        // Twice, so that a sequence is also cut while another one stands in front of it.
        for (uint32_t repeat = 0; repeat < 2; repeat += 1) {
            for (uint32_t index = 0; index < 12 && sequence[index] != 0; index += 1) {
                text_append_code_point(&scratch_text, sequence[index]);
            }
        }
        uint64_t whole_size = scratch_text.count;
        for (uint64_t size = 1; size <= whole_size; size += 1) {
            scratch_text.count = size;
            String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
            bool is_matching = clusters_follow_steps(text);
            if (oracle_has_table_version && !clusters_match_reference(text)) is_matching = false;
            if (cluster_starts_count_mismatches(array_string(&scratch_text), 1) != 0) is_matching = false;
            if (!is_matching) {
                mismatch_count += 1;
                text_report("test_truncated_sequences", 0, sequence_index * 1000 + size, array_string(&scratch_text));
            }
        }
    }
    CHECK(mismatch_count == 0);

    // The joiner of GB11 looks one code point ahead: that code point may be cut off or missing.
    const uint8_t joiner_at_end[] = {0xE2, 0x9D, 0xA4, 0xE2, 0x80, 0x8D};
    String text = fenced_memory_place_at_end(&fence, String{joiner_at_end, sizeof(joiner_at_end)});
    Cluster cluster = cluster_next(text.data, text.size);
    CHECK(cluster.size == 3 && cluster.kind == ClusterKind::Text && cluster.cell_count == 1);
    const uint8_t joiner_before_cut[] = {0xE2, 0x9D, 0xA4, 0xE2, 0x80, 0x8D, 0xE2, 0x9D};
    text = fenced_memory_place_at_end(&fence, String{joiner_before_cut, sizeof(joiner_before_cut)});
    cluster = cluster_next(text.data, text.size);
    CHECK(cluster.size == 3 && cluster.kind == ClusterKind::Text && cluster.cell_count == 1);
    cluster = cluster_next(text.data + 3, text.size - 3);
    CHECK(cluster.size == 3 && cluster.kind == ClusterKind::Invisible && cluster.code_point == ZERO_WIDTH_JOINER);
    cluster = cluster_next(text.data + 6, text.size - 6);
    CHECK(cluster.size == 1 && cluster.kind == ClusterKind::InvalidByte && cluster.code_point == 0xE2);
}

// Clusters that end exactly at, one byte below and one code point above the size limit.
static void test_size_limit() {
    constexpr ClusterKind TEXT = ClusterKind::Text;
    constexpr uint32_t MARK_OF_3_BYTES = 0x20D7;
    constexpr uint32_t MARK_OF_4_BYTES = 0x1D167;
    CHECK(CLUSTER_SIZE_LIMIT == 64);
    for (uint64_t mark_count = 28; mark_count <= 36; mark_count += 1) {
        scratch_text.count = 0;
        text_append_code_point(&scratch_text, 'a');
        text_append_repeated(&scratch_text, COMBINING_ACUTE, mark_count);
        text_append_code_point(&scratch_text, 'b');
        uint64_t first_mark_count = minimum<uint64_t>(mark_count, 31);
        uint64_t left_mark_count = mark_count - first_mark_count;
        const ExpectedRun runs[] = {{(uint32_t)(1 + 2 * first_mark_count), 1, 1, TEXT},
                                    {(uint32_t)(2 * left_mark_count), left_mark_count > 0 ? 1u : 0u, 1, TEXT},
                                    {1, 1, 1, TEXT}};
        CHECK(text_has_runs(array_string(&scratch_text), runs, 3, 1));
    }
    // 64 bytes exactly: a letter of two bytes and 31 marks, then one more mark that does not fit.
    scratch_text.count = 0;
    text_append_code_point(&scratch_text, 0x00E9);
    text_append_repeated(&scratch_text, COMBINING_ACUTE, 32);
    const ExpectedRun exact[] = {{64, 1, 1, TEXT}, {2, 1, 1, TEXT}};
    CHECK(text_has_runs(array_string(&scratch_text), exact, 2, 1));

    // The last code point that fits ends at 62 or 63; a longer one behind it starts the next cluster
    // even though a shorter one would still have fitted.
    scratch_text.count = 0;
    text_append_code_point(&scratch_text, 'a');
    text_append_repeated(&scratch_text, COMBINING_ACUTE, 30);
    text_append_code_point(&scratch_text, MARK_OF_4_BYTES);
    text_append_code_point(&scratch_text, COMBINING_ACUTE);
    const ExpectedRun cut_before_4[] = {{61, 1, 1, TEXT}, {6, 1, 1, TEXT}};
    CHECK(text_has_runs(array_string(&scratch_text), cut_before_4, 2, 1));

    scratch_text.count = 0;
    text_append_code_point(&scratch_text, 'a');
    text_append_repeated(&scratch_text, COMBINING_ACUTE, 30);
    text_append_code_point(&scratch_text, MARK_OF_3_BYTES);
    text_append_code_point(&scratch_text, COMBINING_ACUTE);
    const ExpectedRun fits_3[] = {{64, 1, 1, TEXT}, {2, 1, 1, TEXT}};
    CHECK(text_has_runs(array_string(&scratch_text), fits_3, 2, 1));

    // What is cut off forms clusters by the same rules, so a tag or a joiner that only stayed
    // because of the first code point of its cluster is Invisible once it starts one.
    scratch_text.count = 0;
    text_append_code_point(&scratch_text, FLAG_BASE);
    text_append_repeated(&scratch_text, 0xE0061, 20);
    const ExpectedRun tags[] = {{64, 1, 2, TEXT}, {4, 5, 6, ClusterKind::Invisible}};
    CHECK(text_has_runs(array_string(&scratch_text), tags, 2, 1));

    scratch_text.count = 0;
    text_append_code_point(&scratch_text, 0x4E00);
    text_append_repeated(&scratch_text, ZERO_WIDTH_NON_JOINER, 25);
    const ExpectedRun non_joiners[] = {{63, 1, 2, TEXT}, {3, 5, 4, ClusterKind::Invisible}};
    CHECK(text_has_runs(array_string(&scratch_text), non_joiners, 2, 1));

    // A wide code point that is cut off does not widen the cluster it would have been in.
    scratch_text.count = 0;
    text_append_code_point(&scratch_text, 'a');
    text_append_repeated(&scratch_text, COMBINING_ACUTE, 30);
    text_append_code_point(&scratch_text, 0x1F3FB);
    const ExpectedRun wide_cut_off[] = {{61, 1, 1, TEXT}, {4, 1, 2, TEXT}};
    CHECK(text_has_runs(array_string(&scratch_text), wide_cut_off, 2, 1));

    // Neither does what only widens together with a code point in front of it. A joiner between two
    // narrow pictographs is in their cluster, which then is two cells, only where the second one
    // fits; otherwise it stands alone between them.
    constexpr uint32_t NARROW_PICTOGRAPH = 0x2764;
    static const uint64_t MARK_COUNTS[] = {27, 28, 29, 30};
    for (uint64_t index = 0; index < sizeof(MARK_COUNTS) / sizeof(uint64_t); index += 1) {
        uint64_t mark_count = MARK_COUNTS[index];
        scratch_text.count = 0;
        text_append_code_point(&scratch_text, NARROW_PICTOGRAPH);
        text_append_repeated(&scratch_text, COMBINING_ACUTE, mark_count);
        text_append_code_point(&scratch_text, ZERO_WIDTH_JOINER);
        text_append_code_point(&scratch_text, NARROW_PICTOGRAPH);
        uint32_t joined_size = (uint32_t)(3 + 2 * mark_count + 3);
        const ExpectedRun whole[] = {{joined_size + 3, 1, 2, TEXT}};
        const ExpectedRun cut[] = {{joined_size - 3, 1, 1, TEXT}, {3, 1, 4, ClusterKind::Invisible}, {3, 1, 1, TEXT}};
        bool is_whole = joined_size + 3 <= CLUSTER_SIZE_LIMIT;
        CHECK(text_has_runs(array_string(&scratch_text), is_whole ? whole : cut, is_whole ? 1 : 3, 1));
    }

    scratch_text.count = 0;
    text_append_repeated(&scratch_text, 0x0600, 30);
    text_append_code_point(&scratch_text, NARROW_PICTOGRAPH);
    text_append_code_point(&scratch_text, EMOJI_VARIATION_SELECTOR);
    const ExpectedRun selector_cut_off[] = {{63, 1, 1, TEXT}, {3, 1, 4, ClusterKind::Invisible}};
    CHECK(text_has_runs(array_string(&scratch_text), selector_cut_off, 2, 1));
}

// Whether `text`, which has no letter of another script, hides no joiner, has the clusters of the
// reference, and both cluster_start functions agree with them at every offset.
static bool joiner_text_is_matching(String text) {
    String placed = fenced_memory_place_at_end(&fence, text);
    if (!clusters_hide_no_joiner(placed) || !clusters_follow_steps(placed)) return false;
    if (oracle_has_table_version && !clusters_match_reference(placed)) return false;
    if (!clusters_need_no_more_bytes(text)) return false;
    return cluster_starts_count_mismatches(text, 1) == 0;
}

// The size limit at every position of a joiner sequence: a joiner is in a Text cluster only
// together with the pictograph behind it.
static void test_joiner_at_size_limit() {
    constexpr ClusterKind TEXT = ClusterKind::Text;
    constexpr uint32_t MARK_OF_3_BYTES = 0x20D7;
    constexpr uint32_t MODIFIER = 0x1F3FD;
    // Narrow pictographs of two, three and four bytes.
    static const uint32_t PICTOGRAPHS[] = {0x00A9, 0x2764, 0x1F441};
    constexpr uint64_t PICTOGRAPH_COUNT = sizeof(PICTOGRAPHS) / sizeof(uint32_t);
    for (uint64_t index = 0; index < PICTOGRAPH_COUNT; index += 1) {
        CHECK_CLUSTERS(CODE_POINTS(PICTOGRAPHS[index], 'x'), {(uint32_t)index + 2, PICTOGRAPHS[index], 1, TEXT},
                       {1, 'x', 1, TEXT});
    }

    // A pictograph with marks up to `head_size` bytes, a joiner, a pictograph, a letter: one cluster
    // of two cells while the second pictograph fits. From there on the first pictograph is alone
    // with its marks and one cell, whether the joiner would still fit or not.
    uint64_t mismatch_count = 0;
    for (uint64_t first = 0; first < PICTOGRAPH_COUNT; first += 1) {
        for (uint32_t head_size = (uint32_t)first + 2; head_size <= CLUSTER_SIZE_LIMIT; head_size += 1) {
            uint32_t mark_size = head_size - ((uint32_t)first + 2);
            if (mark_size == 1) continue;
            for (uint64_t second = 0; second < PICTOGRAPH_COUNT; second += 1) {
                scratch_text.count = 0;
                text_append_code_point(&scratch_text, PICTOGRAPHS[first]);
                if (mark_size % 2 == 1) text_append_code_point(&scratch_text, MARK_OF_3_BYTES);
                text_append_repeated(&scratch_text, COMBINING_ACUTE, mark_size / 2 - mark_size % 2);
                text_append_code_point(&scratch_text, ZERO_WIDTH_JOINER);
                text_append_code_point(&scratch_text, PICTOGRAPHS[second]);
                text_append_code_point(&scratch_text, 'x');

                uint32_t second_size = (uint32_t)second + 2;
                uint32_t joined_size = head_size + 3 + second_size;
                const ExpectedRun joined[] = {{joined_size, 1, 2, TEXT}, {1, 1, 1, TEXT}};
                const ExpectedRun cut[] = {
                    {head_size, 1, 1, TEXT}, {3, 1, 4, ClusterKind::Invisible}, {second_size, 1, 1, TEXT}, {1, 1, 1, TEXT}};
                bool is_joined = joined_size <= CLUSTER_SIZE_LIMIT;
                String text = array_string(&scratch_text);
                if (text_has_runs(text, is_joined ? joined : cut, is_joined ? 2 : 4, 1) && clusters_hide_no_joiner(text)) {
                    continue;
                }
                mismatch_count += 1;
                text_report("test_joiner_at_size_limit, one joiner", 0, (first * 100 + head_size) * 10 + second, text);
            }
        }
    }
    CHECK(mismatch_count == 0);

    // Chains of joiner sequences behind a pictograph with `shift_size` bytes of marks, so that the
    // limit cuts the first cluster in front of every code point of a sequence, of which the longest
    // has 25 bytes, and the clusters behind it wherever that leaves them. The chain ends with a
    // pictograph or with a joiner.
    static const uint32_t UNITS[][8] = {
        {ZERO_WIDTH_JOINER, 0x1F469},
        {ZERO_WIDTH_JOINER, 0x2764},
        {ZERO_WIDTH_JOINER, 0x00A9},
        {EMOJI_VARIATION_SELECTOR, ZERO_WIDTH_JOINER, 0x2764},
        {MODIFIER, ZERO_WIDTH_JOINER, 0x1F469},
        {COMBINING_ACUTE, ZERO_WIDTH_JOINER, 0x1F441},
        {ZERO_WIDTH_JOINER, 0x2764, EMOJI_VARIATION_SELECTOR, ZERO_WIDTH_JOINER, 0x1F469, MODIFIER, ZERO_WIDTH_JOINER,
         0x00A9},
        {ZERO_WIDTH_JOINER, 0x1F469, ZERO_WIDTH_JOINER, ZERO_WIDTH_JOINER, 0x2764, COMBINING_ACUTE},
    };
    constexpr uint64_t CHAIN_SIZE = 200;
    uint64_t chain_mismatch_count = 0;
    for (uint64_t unit_index = 0; unit_index < sizeof(UNITS) / sizeof(UNITS[0]); unit_index += 1) {
        const uint32_t *unit = UNITS[unit_index];
        uint64_t unit_count = 0;
        while (unit_count < 8 && unit[unit_count] != 0) unit_count += 1;
        for (uint64_t shift_size = 0; shift_size <= 30; shift_size += 1) {
            if (shift_size == 1) continue;
            for (uint32_t ending = 0; ending < 2; ending += 1) {
                scratch_text.count = 0;
                text_append_code_point(&scratch_text, 0x1F469);
                if (shift_size % 2 == 1) text_append_code_point(&scratch_text, MARK_OF_3_BYTES);
                text_append_repeated(&scratch_text, COMBINING_ACUTE, shift_size / 2 - shift_size % 2);
                uint64_t unit_offset = 0;
                bool is_at_ending = false;
                while (scratch_text.count < CHAIN_SIZE || !is_at_ending) {
                    uint32_t code_point = unit[unit_offset % unit_count];
                    text_append_code_point(&scratch_text, code_point);
                    is_at_ending = (code_point == ZERO_WIDTH_JOINER) == (ending == 1);
                    unit_offset += 1;
                }
                if (joiner_text_is_matching(array_string(&scratch_text))) continue;
                chain_mismatch_count += 1;
                text_report("test_joiner_at_size_limit, chains", 0, (unit_index * 100 + shift_size) * 2 + ending,
                            array_string(&scratch_text));
            }
        }
    }
    CHECK(chain_mismatch_count == 0);

    // Random texts of what joiner sequences are made of, with little else in between.
    static const uint32_t PARTS[] = {
        ZERO_WIDTH_JOINER, ZERO_WIDTH_JOINER,        ZERO_WIDTH_JOINER, 0x00A9,          0x2764, 0x1F441, 0x1F469, 0x1F469,
        MODIFIER,          EMOJI_VARIATION_SELECTOR, COMBINING_ACUTE,   MARK_OF_3_BYTES, 0x0600, 0x0903,  'a'};
    constexpr uint64_t SEED = 67;
    uint64_t random_state = SEED;
    uint64_t round_count = scaled_round_count(12000);
    uint64_t random_mismatch_count = 0;
    for (uint64_t round = 0; round < round_count; round += 1) {
        uint64_t text_size = 1 + random_next(&random_state) % 200;
        uint32_t part = 0;
        scratch_text.count = 0;
        while (scratch_text.count < text_size) {
            uint64_t roll = random_next(&random_state);
            // Mostly a joiner between pictographs, so that chains reach the limit.
            if ((roll >> 32) % 8 == 0) {
                part = PARTS[roll % (sizeof(PARTS) / sizeof(uint32_t))];
            } else if (part == ZERO_WIDTH_JOINER) {
                part = PICTOGRAPHS[roll % PICTOGRAPH_COUNT];
            } else {
                part = ZERO_WIDTH_JOINER;
            }
            text_append_code_point(&scratch_text, part);
        }
        if (joiner_text_is_matching(array_string(&scratch_text))) continue;
        random_mismatch_count += 1;
        text_report("test_joiner_at_size_limit, random", SEED, round, array_string(&scratch_text));
    }
    CHECK(random_mismatch_count == 0);
}

static bool escape_has_digits(Cluster cluster, String expected_digits) {
    uint8_t digits[6] = {};
    uint32_t digit_count = cluster_write_escape_digits(cluster, digits, sizeof(digits));
    return string_equals(String{digits, digit_count}, expected_digits);
}

// The digits of every escape cluster there is: all control codes, all invalid bytes, all Invisible
// code points. snprintf is the oracle.
static void test_escape_digits() {
    uint64_t mismatch_count = 0;
    uint64_t escape_count = 0;
    for (uint32_t value = 0; value < CODE_POINT_COUNT + 0x80; value += 1) {
        scratch_text.count = 0;
        if (value < CODE_POINT_COUNT) {
            if (value >= 0xD800 && value <= 0xDFFF) continue;
            text_append_code_point(&scratch_text, value);
        } else {
            *array_append(&scratch_text) = (uint8_t)(value - CODE_POINT_COUNT + 0x80);
        }
        String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
        Cluster cluster = cluster_next(text.data, text.size);
        if (cluster.kind == ClusterKind::Text || cluster.kind == ClusterKind::TabCharacter) continue;
        escape_count += 1;

        uint32_t expected_count = text.size == 1 ? 2 : (cluster.code_point <= 0xFFFF ? 4 : 6);
        char expected_digits[8];
        if (expected_count == 2) snprintf(expected_digits, sizeof(expected_digits), "%02X", cluster.code_point);
        if (expected_count == 4) snprintf(expected_digits, sizeof(expected_digits), "%04X", cluster.code_point);
        if (expected_count == 6) snprintf(expected_digits, sizeof(expected_digits), "%06X", cluster.code_point);
        // Six bytes directly in front of the fence: a seventh digit would fault.
        const uint8_t unwritten[6] = {'?', '?', '?', '?', '?', '?'};
        uint8_t *digits = (uint8_t *)fenced_memory_place_at_end(&fence, String{unwritten, 6}).data;
        uint32_t digit_count = cluster_write_escape_digits(cluster, digits, 6);
        bool is_matching = digit_count == expected_count && digit_count == cluster.cell_count &&
                           memcmp(digits, expected_digits, expected_count) == 0;
        for (uint32_t index = expected_count; index < 6; index += 1) {
            if (digits[index] != '?') is_matching = false;
        }
        if (!is_matching) mismatch_count += 1;
        // A buffer of exactly the digits, which ends at the fence, and every smaller one, which is
        // refused and stays as it was.
        for (uint32_t capacity = 0; capacity <= expected_count; capacity += 1) {
            uint8_t *exact_digits = (uint8_t *)fenced_memory_place_at_end(&fence, String{unwritten, capacity}).data;
            uint32_t written_count = cluster_write_escape_digits(cluster, exact_digits, capacity);
            bool is_refused = written_count == 0 && memcmp(exact_digits, unwritten, capacity) == 0;
            bool is_written = written_count == expected_count && memcmp(exact_digits, expected_digits, expected_count) == 0;
            if (capacity < expected_count ? !is_refused : !is_written) mismatch_count += 1;
        }
    }
    CHECK(mismatch_count == 0);
    // 31 C0 controls without the tab character, DEL, 32 C1 controls, 128 byte values, and the
    // Invisible code points on top.
    CHECK(escape_count > 31 + 1 + 32 + 128);

    CHECK(escape_has_digits(Cluster{1, 0x0A, 2, ClusterKind::ControlCode}, string_literal("0A")));
    CHECK(escape_has_digits(Cluster{1, 0x7F, 2, ClusterKind::ControlCode}, string_literal("7F")));
    CHECK(escape_has_digits(Cluster{1, 0xFF, 2, ClusterKind::InvalidByte}, string_literal("FF")));
    CHECK(escape_has_digits(Cluster{2, 0x85, 4, ClusterKind::ControlCode}, string_literal("0085")));
    CHECK(escape_has_digits(Cluster{2, 0xAD, 4, ClusterKind::Invisible}, string_literal("00AD")));
    CHECK(escape_has_digits(Cluster{3, 0x200B, 4, ClusterKind::Invisible}, string_literal("200B")));
    CHECK(escape_has_digits(Cluster{3, 0xFFFF, 4, ClusterKind::Invisible}, string_literal("FFFF")));
    CHECK(escape_has_digits(Cluster{4, 0xE0001, 6, ClusterKind::Invisible}, string_literal("0E0001")));
    CHECK(escape_has_digits(Cluster{4, 0x10FFFF, 6, ClusterKind::Invisible}, string_literal("10FFFF")));
}

// Appends the code points of `unit` to `text`, over and over, until the next one would not fit into
// a segment, which leaves fewer than 4 bytes of the segment unused. With `should_cut_last` those are
// filled with the first bytes of that next one, so that the segment ends in the middle of a sequence.
static void segment_fill(Array<uint8_t> *text, const uint32_t *unit, uint64_t unit_count, bool should_cut_last) {
    uint64_t index = 0;
    while (text->count < SEGMENT_SIZE) {
        uint8_t bytes[4];
        uint64_t size = utf8_encode(unit[index % unit_count], bytes, sizeof(bytes));
        uint64_t room = SEGMENT_SIZE - text->count;
        if (size > room && !should_cut_last) break;
        size = minimum(size, room);
        memcpy(array_append(text, size), bytes, size);
        index += 1;
    }
}

// A segment of the largest size, filled with each kind of text whose boundaries cannot be told
// from nearby, whole and with its last sequence cut by the end of the segment: both cluster_start
// functions at its offsets, and its clusters against the reference.
static void test_pathological_segments() {
    static const uint32_t UNITS[][8] = {
        {COMBINING_ACUTE},
        {0x20D7},
        {0x1D167},
        {0x1F3FB},
        {0x0903},
        {0x1F1E6},
        {0x0600},
        {0x1100},
        {0x1161},
        {0x11A8},
        {ZERO_WIDTH_JOINER},
        {ZERO_WIDTH_NON_JOINER},
        {EMOJI_VARIATION_SELECTOR},
        {0xE0061},
        {0x094D},
        {ZERO_WIDTH_JOINER, 0x1F469},
        {ZERO_WIDTH_JOINER, 0x2764},
        {0x2764, EMOJI_VARIATION_SELECTOR, ZERO_WIDTH_JOINER},
        {0x094D, 0x0915},
        {0x094D, ZERO_WIDTH_JOINER, 0x0915},
        {0x0915, 0x0941, 0x094D},
        {0x1F1E6, COMBINING_ACUTE, 0x1F1E7, 0x1F1E8, 0x1F1E9},
        {0x1100, 0x1161, 0x1161, 0x11A8, 0x11A8},
        {0x1F469, 0x1F3FD, ZERO_WIDTH_JOINER},
        {0x0600, 0x0903},
        {COMBINING_ACUTE, COMBINING_GRAPHEME_JOINER},
    };
    static const uint32_t LEADS[] = {0, 'a', 0x00E9, 0x4E00, 0x0628, 0x0915, 0x1F469, FLAG_BASE, 0x0600, 0x1F1E6};
    constexpr uint64_t LEAD_COUNT = sizeof(LEADS) / sizeof(uint32_t);
    uint64_t mismatch_count = 0;
    for (uint64_t unit_index = 0; unit_index < sizeof(UNITS) / sizeof(UNITS[0]); unit_index += 1) {
        const uint32_t *unit = UNITS[unit_index];
        uint64_t code_point_count = 0;
        while (code_point_count < 8 && unit[code_point_count] != 0) code_point_count += 1;
        for (uint64_t variant = 0; variant < 2 * LEAD_COUNT; variant += 1) {
            uint64_t lead_index = variant / 2;
            bool is_cut = variant % 2 == 1;
            // The fast configuration asks at every offset for one lead of every unit and at a sample
            // for the others. The slow configurations try every unit with two of the leads.
            if (round_divisor > 1 && lead_index != unit_index % 5 && lead_index != 5 + unit_index % 5) continue;
            bool is_asked_everywhere = round_divisor == 1 && !is_cut && lead_index == unit_index % LEAD_COUNT;
            scratch_text.count = 0;
            if (LEADS[lead_index] != 0) text_append_code_point(&scratch_text, LEADS[lead_index]);
            segment_fill(&scratch_text, unit, code_point_count, is_cut);
            String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
            bool is_matching = is_cut ? text.size == SEGMENT_SIZE : text.size + 4 > SEGMENT_SIZE;
            if (text.size > SEGMENT_SIZE || !clusters_follow_steps(text)) is_matching = false;
            if (oracle_has_table_version && !clusters_match_reference(text)) is_matching = false;
            if (!clusters_need_no_more_bytes(array_string(&scratch_text))) is_matching = false;
            uint64_t stride = is_asked_everywhere ? 1 : SAMPLE_STRIDE;
            if (cluster_starts_count_mismatches(array_string(&scratch_text), stride) != 0) is_matching = false;
            if (!is_matching) {
                mismatch_count += 1;
                text_report("test_pathological_segments", 0, unit_index * 100 + variant, array_string(&scratch_text));
            }
        }
    }
    CHECK(mismatch_count == 0);

    // Random segments: a few groups of the alphabet each, so that runs are long.
    constexpr uint64_t SEED = 59;
    uint64_t random_state = SEED;
    uint64_t round_count = scaled_round_count(60);
    uint64_t random_mismatch_count = 0;
    for (uint64_t round = 0; round < round_count; round += 1) {
        uint32_t group_count = 1 + (uint32_t)(random_next(&random_state) % 3);
        uint32_t group_indices[3] = {};
        for (uint32_t index = 0; index < group_count; index += 1) {
            group_indices[index] = (uint32_t)(random_next(&random_state) % alphabet.group_count);
        }
        scratch_text.count = 0;
        while (scratch_text.count + 4 <= SEGMENT_SIZE) {
            const AlphabetGroup *group = &alphabet.groups[group_indices[random_next(&random_state) % group_count]];
            uint64_t member_index = random_next(&random_state) % group->code_point_count;
            text_append_code_point(&scratch_text, alphabet.code_points[group->first_index + member_index]);
        }
        if (round % 4 == 0) text_corrupt(&random_state, &scratch_text);
        scratch_text.count = minimum<uint64_t>(scratch_text.count, SEGMENT_SIZE);
        String text = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
        bool is_matching = clusters_follow_steps(text);
        if (oracle_has_table_version && !clusters_match_reference(text)) is_matching = false;
        if (!clusters_need_no_more_bytes(array_string(&scratch_text))) is_matching = false;
        uint64_t stride = round_divisor == 1 ? 7 : SAMPLE_STRIDE;
        if (cluster_starts_count_mismatches(array_string(&scratch_text), stride) != 0) is_matching = false;
        if (!is_matching) {
            random_mismatch_count += 1;
            text_report("test_pathological_segments, random", SEED, round, array_string(&scratch_text));
        }
    }
    CHECK(random_mismatch_count == 0);
}

static const uint8_t SOURCE_CODE_SAMPLE[] =
    "static uint64_t hash_index_home_slot(const HashIndex *index, uint64_t key) {\n"
    "    return hash_uint64(key) & (index->slot_count - 1);\n"
    "}\n"
    "\n"
    "bool hash_index_insert(HashIndex *index, uint64_t key, uint32_t value) {\n"
    "    ASSERT(value != INVALID_INDEX);\n"
    "    if (index->entry_count >= index->entry_limit) return false;\n"
    "    uint64_t slot = hash_index_home_slot(index, key);\n"
    "    while (index->stored_values[slot] != 0) slot = (slot + 1) & (index->slot_count - 1);\n"
    "    index->keys[slot] = key;\n"
    "    index->stored_values[slot] = value + 1;\n"
    "    index->entry_count += 1;\n"
    "    return true;\n"
    "}\n"
    "\n"
    "\t// Tab characters occur too, and so do \"strings\" with 'quotes' and numbers such as 0x9e3779b97f4a7c15ull.\n"
    "\tfor (uint32_t bucket = 0; bucket < 256; bucket++) {\n"
    "\t\tuint64_t bucket_size = bucket_starts[bucket];\n"
    "\t\tbucket_starts[bucket] = start;\n"
    "\t\tstart += bucket_size;\n"
    "\t}\n";

enum struct MeasuredText : uint32_t {
    SourceCode,
    Cjk,
    Emoji,
    CombiningMarks,
    Devanagari,
    Count,
};

static const char *measured_text_name(MeasuredText kind) {
    switch (kind) {
    case MeasuredText::SourceCode: return "ASCII source code";
    case MeasuredText::Cjk: return "CJK text";
    case MeasuredText::Emoji: return "emoji-heavy text";
    case MeasuredText::CombiningMarks: return "text with many combining marks";
    case MeasuredText::Devanagari: return "Devanagari text";
    case MeasuredText::Count: break;
    }
    return "";
}

// Appends one of the `count` code points that start with `first`.
static void text_append_random_code_point(Array<uint8_t> *text, uint64_t *random_state, uint32_t first, uint32_t count) {
    text_append_code_point(text, first + (uint32_t)(random_next(random_state) % count));
}

// Fills `text` up to `size` bytes with text of one kind, drawn with a fixed seed.
static void measured_text_write(MeasuredText kind, Array<uint8_t> *text, uint64_t size) {
    static const uint32_t FAMILY[] = {0x1F468, ZERO_WIDTH_JOINER, 0x1F469, ZERO_WIDTH_JOINER,
                                      0x1F467, ZERO_WIDTH_JOINER, 0x1F466};
    static const uint32_t HEART[] = {0x2764, EMOJI_VARIATION_SELECTOR};
    static const uint32_t KEYCAP[] = {'5', EMOJI_VARIATION_SELECTOR, 0x20E3};
    constexpr uint32_t FIRST_CONSONANT = 0x0915;
    constexpr uint32_t CONSONANT_COUNT = 37;
    constexpr uint32_t VIRAMA = 0x094D;
    constexpr uint32_t FIRST_VOWEL_SIGN = 0x093E;
    constexpr uint32_t VOWEL_SIGN_COUNT = 15;
    constexpr uint32_t ANUSVARA = 0x0902;
    uint64_t random_state = 77 + (uint64_t)kind;
    text->count = 0;
    while (text->count + 64 <= size) {
        uint64_t roll = random_next(&random_state) % 100;
        if (kind == MeasuredText::SourceCode) {
            uint64_t room = size - text->count;
            uint64_t copied_size = minimum<uint64_t>(room, sizeof(SOURCE_CODE_SAMPLE) - 1);
            memcpy(array_append(text, copied_size), SOURCE_CODE_SAMPLE, copied_size);
        } else if (kind == MeasuredText::Cjk) {
            if (roll < 70) {
                text_append_random_code_point(text, &random_state, 0x4E00, 0x5000);
            } else if (roll < 85) {
                text_append_random_code_point(text, &random_state, 0x3041, 0x53);
            } else if (roll < 92) {
                text_append_random_code_point(text, &random_state, 0x30A1, 0x5A);
            } else if (roll < 97) {
                text_append_code_point(text, roll % 2 == 0 ? 0x3001 : 0x3002);
            } else if (roll < 99) {
                text_append_random_code_point(text, &random_state, '0', 10);
            } else {
                text_append_code_point(text, '\n');
            }
        } else if (kind == MeasuredText::Emoji) {
            if (roll < 35) {
                text_append_random_code_point(text, &random_state, 0x1F600, 0x50);
            } else if (roll < 45) {
                text_append_code_point(text, 0x1F44B);
                text_append_random_code_point(text, &random_state, 0x1F3FB, 5);
            } else if (roll < 55) {
                text_append_code_points(text, FAMILY, sizeof(FAMILY) / sizeof(uint32_t));
            } else if (roll < 65) {
                text_append_random_code_point(text, &random_state, 0x1F1E6, 26);
                text_append_random_code_point(text, &random_state, 0x1F1E6, 26);
            } else if (roll < 73) {
                text_append_code_points(text, HEART, sizeof(HEART) / sizeof(uint32_t));
            } else if (roll < 76) {
                text_append_code_points(text, KEYCAP, sizeof(KEYCAP) / sizeof(uint32_t));
            } else if (roll < 90) {
                text_append_code_point(text, ' ');
            } else {
                text_append_random_code_point(text, &random_state, 'a', 26);
            }
        } else if (kind == MeasuredText::CombiningMarks) {
            if (roll < 15) {
                text_append_code_point(text, ' ');
            } else {
                text_append_random_code_point(text, &random_state, 'a', 26);
                uint64_t mark_count = random_next(&random_state) % 4;
                for (uint64_t mark = 0; mark < mark_count; mark += 1) {
                    text_append_random_code_point(text, &random_state, 0x0300, 0x30);
                }
            }
        } else {
            // Words of syllables: a consonant or a conjunct of two, mostly with a vowel sign.
            if (roll < 25) {
                text_append_code_point(text, ' ');
            } else {
                text_append_random_code_point(text, &random_state, FIRST_CONSONANT, CONSONANT_COUNT);
                if (roll < 40) {
                    text_append_code_point(text, VIRAMA);
                    text_append_random_code_point(text, &random_state, FIRST_CONSONANT, CONSONANT_COUNT);
                }
                if (roll % 4 != 0) {
                    text_append_random_code_point(text, &random_state, FIRST_VOWEL_SIGN, VOWEL_SIGN_COUNT);
                }
                if (roll % 8 == 1) text_append_code_point(text, ANUSVARA);
            }
        }
    }
    if (text->count < size) {
        uint64_t padding_size = size - text->count;
        memset(array_append(text, padding_size), ' ', padding_size);
    }
}

static uint64_t clusters_count_cells(String text) {
    uint64_t cell_total = 0;
    for (uint64_t offset = 0; offset < text.size;) {
        Cluster cluster = cluster_next(text.data + offset, text.size - offset);
        cell_total += cluster.cell_count;
        offset += cluster.size;
    }
    return cell_total;
}

struct WorstSegment {
    const char *name;
    uint32_t unit[2];
};

// What cluster_next costs per byte of several kinds of text, and what cluster_start_before costs at
// random offsets of them and in its worst case. Every result goes into a CHECK, so that no call can
// be optimized away.
static void measure_speed() {
    constexpr uint32_t REPEAT_COUNT = 3;
    uint64_t text_size = (IS_OPTIMIZED_BUILD && !memory_is_guarded()) ? (16 << 20) : (1 << 20);
    Array<uint8_t> text = array_create<uint8_t>(text_size);
    for (uint32_t kind = 0; kind < (uint32_t)MeasuredText::Count; kind += 1) {
        const char *name = measured_text_name((MeasuredText)kind);
        measured_text_write((MeasuredText)kind, &text, text_size);
        uint64_t best_nanoseconds = UINT64_MAX;
        uint64_t best_thread_nanoseconds = UINT64_MAX;
        uint64_t cell_total = 0;
        for (uint32_t repeat = 0; repeat < REPEAT_COUNT; repeat += 1) {
            TestTimes start_times = test_times_now();
            cell_total = clusters_count_cells(array_string(&text));
            TestTimes times = test_times_since(start_times);
            best_nanoseconds = minimum(best_nanoseconds, times.clock_nanoseconds);
            best_thread_nanoseconds = minimum(best_thread_nanoseconds, times.thread_nanoseconds);
        }
        double nanoseconds_per_byte = (double)best_nanoseconds / (double)text.count;
        printf("text_unicode: cluster_next over %llu MB of %s: %.2f ns per byte\n", (unsigned long long)(text.count >> 20),
               name, nanoseconds_per_byte);
        CHECK(cell_total > 0 && cell_total <= 2 * text.count);
        CHECK((double)best_thread_nanoseconds / (double)text.count < CLUSTER_NEXT_NANOSECONDS_PER_BYTE_BOUND);

        // cluster_start_before at random offsets of the same text, one segment at a time.
        uint64_t call_count = (1 << 20) / round_divisor;
        uint64_t segment_count = text.count / SEGMENT_SIZE;
        best_nanoseconds = UINT64_MAX;
        uint64_t start_total = 0;
        for (uint32_t repeat = 0; repeat < REPEAT_COUNT; repeat += 1) {
            uint64_t random_state = 99;
            TestTimes start_times = test_times_now();
            for (uint64_t call = 0; call < call_count; call += 1) {
                uint64_t random_value = random_next(&random_state);
                String segment = {text.items + (random_value >> 32) % segment_count * SEGMENT_SIZE, SEGMENT_SIZE};
                start_total += cluster_start_before(segment, 1 + (random_value & 0xFFFFFFFF) % SEGMENT_SIZE);
            }
            TestTimes times = test_times_since(start_times);
            best_nanoseconds = minimum(best_nanoseconds, times.clock_nanoseconds);
            best_thread_nanoseconds = minimum(best_thread_nanoseconds, times.thread_nanoseconds);
        }
        double nanoseconds_per_call = (double)best_nanoseconds / (double)call_count;
        printf("text_unicode: cluster_start_before at random offsets of %s: %.1f ns per call\n", name, nanoseconds_per_call);
        CHECK(start_total < REPEAT_COUNT * call_count * SEGMENT_SIZE);
        CHECK((double)best_thread_nanoseconds / (double)call_count < CLUSTER_START_NANOSECONDS_PER_CALL_BOUND);
    }
    array_destroy(&text);

    // The worst case of cluster_start_before: a segment that is one run from its first byte, asked
    // at its end, so that the whole segment is walked back and forth.
    static const WorstSegment WORST_SEGMENTS[] = {
        {"combining marks of 2 bytes", {COMBINING_ACUTE}},
        {"combining marks of 4 bytes", {0x1D167}},
        {"Prepend", {0x0600}},
        {"regional indicators", {0x1F1E6}},
        {"zero width joiners", {ZERO_WIDTH_JOINER}},
        {"Hangul L", {0x1100}},
        {"a joiner chain of pictographs", {ZERO_WIDTH_JOINER, 0x1F469}},
        {"an Indic conjunct chain", {0x094D, 0x0915}},
    };
    constexpr uint64_t WORST_CALL_COUNT = 200;
    for (uint64_t index = 0; index < sizeof(WORST_SEGMENTS) / sizeof(WorstSegment); index += 1) {
        const WorstSegment *worst = &WORST_SEGMENTS[index];
        scratch_text.count = 0;
        segment_fill(&scratch_text, worst->unit, worst->unit[1] == 0 ? 1 : 2, false);
        String segment = fenced_memory_place_at_end(&fence, array_string(&scratch_text));
        uint64_t expected_start = cluster_start_before(segment, segment.size);
        uint64_t best_nanoseconds = UINT64_MAX;
        uint64_t best_thread_nanoseconds = UINT64_MAX;
        uint64_t start_total = 0;
        for (uint32_t repeat = 0; repeat < REPEAT_COUNT; repeat += 1) {
            TestTimes start_times = test_times_now();
            for (uint64_t call = 0; call < WORST_CALL_COUNT; call += 1) {
                start_total += cluster_start_before(segment, segment.size);
            }
            TestTimes times = test_times_since(start_times);
            best_nanoseconds = minimum(best_nanoseconds, times.clock_nanoseconds);
            best_thread_nanoseconds = minimum(best_thread_nanoseconds, times.thread_nanoseconds);
        }
        double nanoseconds_per_call = (double)best_nanoseconds / (double)WORST_CALL_COUNT;
        double nanoseconds_per_byte = nanoseconds_per_call / (double)segment.size;
        printf("text_unicode: cluster_start_before at the end of a segment of %s: %.1f us per call, %.2f ns per byte\n",
               worst->name, nanoseconds_per_call / 1e3, nanoseconds_per_byte);
        CHECK(start_total == REPEAT_COUNT * WORST_CALL_COUNT * expected_start);
        CHECK((double)best_thread_nanoseconds / (double)WORST_CALL_COUNT / (double)segment.size <
              CLUSTER_START_NANOSECONDS_PER_BYTE_BOUND);
    }
}

int32_t main() {
    if (!IS_OPTIMIZED_BUILD) round_divisor *= 4;
    if (memory_is_guarded()) round_divisor *= 4;

    scratch_text = array_create<uint8_t>(TEXT_SIZE_LIMIT);
    scratch_items = array_create<ReferenceItem>(TEXT_SIZE_LIMIT);
    scratch_boundary_flags = array_create<uint8_t>(TEXT_SIZE_LIMIT + 1);
    scratch_oracle_flags = array_create<uint8_t>(TEXT_SIZE_LIMIT + 1);
    scratch_units = array_create<UChar>(2 * SEGMENT_SIZE);
    scratch_unit_items = array_create<uint32_t>(2 * SEGMENT_SIZE + 1);
    fence = fenced_memory_create(TEXT_SIZE_LIMIT);
    oracle_create();
    alphabet_create();

    test_tables_against_generator();
    test_documented_cases();
    test_classes();
    test_every_code_point_alone();
    test_every_code_point_in_context();
    test_reference_against_icu();
    test_clusters_against_icu();
    test_clusters_against_reference();
    test_every_short_text();
    test_cluster_starts_of_random_text();
    test_combining_mark_megabyte();
    test_regional_indicator_runs();
    test_zero_width_joiner_chains();
    test_invalid_utf8();
    test_truncated_sequences();
    test_size_limit();
    test_joiner_at_size_limit();
    test_escape_digits();
    test_pathological_segments();
    measure_speed();

    fenced_memory_destroy(&fence);
    array_destroy(&oracle_properties);
    array_destroy(&scratch_unit_items);
    array_destroy(&scratch_units);
    array_destroy(&scratch_oracle_flags);
    array_destroy(&scratch_boundary_flags);
    array_destroy(&scratch_items);
    array_destroy(&scratch_text);
    return test_finish("text_unicode");
}
