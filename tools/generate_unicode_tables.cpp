// Writes src/text/unicode_tables.inc: the properties of every code point that text/unicode.h needs,
// read from the ICU library of the macOS this runs on, as the three-stage table that
// text/unicode_record.h describes.
//
//     cmake --build <build directory> --target unicode_tables
//
// unicode.cpp relies on a few facts about the properties (which values occur together, what ASCII
// is). They are checked here, and nothing is written when one of them no longer holds: then
// unicode.cpp has to learn the new case first.

#include <cstdio>
#include <unicode/uchar.h>
#include <unicode/uversion.h>

#include "base/base.h"
#include "base/memory.h"
#include "text/unicode.h"
#include "text/unicode_record.h"

constexpr uint64_t TABLE_SIZE_LIMIT = 64 * 1024;
constexpr uint64_t PATH_SIZE_LIMIT = 4096;

// uscript.h is not part of the SDK. ICU never changes a script code; script_codes_are_valid checks
// these against letters whose script is beyond doubt.
constexpr int32_t SCRIPT_COMMON = 0;
constexpr int32_t SCRIPT_CYRILLIC = 8;
constexpr int32_t SCRIPT_GREEK = 14;
constexpr int32_t SCRIPT_LATIN = 25;

static bool code_point_has(uint32_t code_point, UProperty property) {
    return u_hasBinaryProperty((UChar32)code_point, property) != 0;
}

static int32_t code_point_script(uint32_t code_point) {
    return u_getIntPropertyValue((UChar32)code_point, UCHAR_SCRIPT);
}

static bool script_codes_are_valid() {
    return code_point_script('A') == SCRIPT_LATIN && code_point_script(0x03A9) == SCRIPT_GREEK &&
           code_point_script(0x0416) == SCRIPT_CYRILLIC && code_point_script('1') == SCRIPT_COMMON &&
           code_point_script(0x05D0) != SCRIPT_COMMON && code_point_script(0x4E00) != SCRIPT_LATIN;
}

static bool code_point_is_control_code(uint32_t code_point) {
    return code_point < 0x20 || (code_point >= 0x7F && code_point <= 0x9F);
}

static bool break_class_compute(uint32_t code_point, BreakClass *break_class) {
    int32_t cluster_break = u_getIntPropertyValue((UChar32)code_point, UCHAR_GRAPHEME_CLUSTER_BREAK);
    int32_t conjunct_break = u_getIntPropertyValue((UChar32)code_point, UCHAR_INDIC_CONJUNCT_BREAK);
    bool is_pictographic = code_point_has(code_point, UCHAR_EXTENDED_PICTOGRAPHIC);
    bool is_outside_conjunct = conjunct_break == U_INCB_NONE;
    switch (cluster_break) {
    case U_GCB_OTHER:
        if (is_pictographic && is_outside_conjunct) {
            *break_class = BreakClass::ExtendedPictographic;
        } else if (!is_pictographic && conjunct_break == U_INCB_CONSONANT) {
            *break_class = BreakClass::Consonant;
        } else if (!is_pictographic && is_outside_conjunct) {
            *break_class = BreakClass::Other;
        } else {
            return false;
        }
        return true;
    case U_GCB_EXTEND:
        if (is_pictographic) return false;
        if (conjunct_break == U_INCB_EXTEND) {
            *break_class = BreakClass::Extend;
        } else if (conjunct_break == U_INCB_LINKER) {
            *break_class = BreakClass::Linker;
        } else if (is_outside_conjunct) {
            *break_class = BreakClass::ExtendOutsideConjunct;
        } else {
            return false;
        }
        return true;
    case U_GCB_ZWJ:
        *break_class = BreakClass::ZeroWidthJoiner;
        return !is_pictographic && conjunct_break == U_INCB_EXTEND && code_point == 0x200D;
    case U_GCB_CONTROL:
    case U_GCB_CR:
    case U_GCB_LF: *break_class = BreakClass::Control; break;
    case U_GCB_SPACING_MARK: *break_class = BreakClass::SpacingMark; break;
    case U_GCB_PREPEND: *break_class = BreakClass::Prepend; break;
    case U_GCB_L: *break_class = BreakClass::HangulL; break;
    case U_GCB_V: *break_class = BreakClass::HangulV; break;
    case U_GCB_T: *break_class = BreakClass::HangulT; break;
    case U_GCB_LV: *break_class = BreakClass::HangulLV; break;
    case U_GCB_LVT: *break_class = BreakClass::HangulLVT; break;
    case U_GCB_REGIONAL_INDICATOR: *break_class = BreakClass::RegionalIndicator; break;
    default: return false;
    }
    return !is_pictographic && is_outside_conjunct;
}

static uint32_t invisible_flags_compute(uint32_t code_point, BreakClass break_class) {
    int8_t category = u_charType((UChar32)code_point);
    bool is_invisible = code_point_has(code_point, UCHAR_DEFAULT_IGNORABLE_CODE_POINT) ||
                        category == U_LINE_SEPARATOR || category == U_PARAGRAPH_SEPARATOR ||
                        (category == U_FORMAT_CHAR && break_class != BreakClass::Prepend) ||
                        code_point_has(code_point, UCHAR_NONCHARACTER_CODE_POINT) ||
                        (category == U_SPACE_SEPARATOR && code_point != 0x0020 && code_point != 0x3000);
    if (!is_invisible) return 0;

    uint32_t flags = RECORD_IS_INVISIBLE;
    if (code_point == 0xFE0E || code_point == 0xFE0F) flags |= RECORD_IS_KEPT_AFTER_EMOJI;
    if (code_point == 0x200D) flags |= RECORD_IS_KEPT_BETWEEN_PICTOGRAPHS;
    if (code_point >= 0xE0020 && code_point <= 0xE007F) flags |= RECORD_IS_KEPT_AFTER_FLAG;
    if (code_point == 0x200C || code_point == 0x200D || code_point == 0x034F ||
        code_point_has(code_point, UCHAR_VARIATION_SELECTOR) || (code_point >= 0x180B && code_point <= 0x180D) ||
        code_point == 0x180F || code_point == 0x17B4 || code_point == 0x17B5) {
        flags |= RECORD_IS_KEPT_IN_OTHER_SCRIPT;
    }
    return flags;
}

static CodePointClass code_point_class_compute(uint32_t code_point) {
    if (code_point_has(code_point, UCHAR_WHITE_SPACE)) return CodePointClass::Whitespace;
    uint32_t category_mask = U_GET_GC_MASK((UChar32)code_point);
    if ((category_mask & (U_GC_L_MASK | U_GC_M_MASK | U_GC_N_MASK | U_GC_PC_MASK)) != 0) return CodePointClass::Word;
    return CodePointClass::Punctuation;
}

static bool record_compute(uint32_t code_point, uint16_t *record, const char **problem) {
    BreakClass break_class = BreakClass::Other;
    if (!break_class_compute(code_point, &break_class)) {
        *problem = "Grapheme_Cluster_Break, Indic_Conjunct_Break and Extended_Pictographic combine in a way "
                   "BreakClass cannot express";
        return false;
    }
    uint32_t flags = invisible_flags_compute(code_point, break_class);
    bool is_invisible = (flags & RECORD_IS_INVISIBLE) != 0;
    bool is_control_code = u_charType((UChar32)code_point) == U_CONTROL_CHAR;
    if (is_control_code != code_point_is_control_code(code_point)) {
        *problem = "general category Cc is no longer exactly the C0 controls, DEL and the C1 controls";
        return false;
    }
    if (is_control_code && (break_class != BreakClass::Control || is_invisible)) {
        *problem = "a control code is Invisible or does not have Grapheme_Cluster_Break Control";
        return false;
    }
    if (break_class == BreakClass::Control && !is_control_code && !is_invisible) {
        *problem = "Grapheme_Cluster_Break is Control, but the code point is neither a control code nor Invisible";
        return false;
    }

    int32_t width = u_getIntPropertyValue((UChar32)code_point, UCHAR_EAST_ASIAN_WIDTH);
    if (width == U_EA_WIDE || width == U_EA_FULLWIDTH) flags |= RECORD_IS_WIDE;
    if (code_point_has(code_point, UCHAR_EMOJI)) flags |= RECORD_IS_EMOJI;
    int32_t script = code_point_script(code_point);
    bool is_letter = (U_GET_GC_MASK((UChar32)code_point) & U_GC_L_MASK) != 0;
    bool is_other_script = script != SCRIPT_LATIN && script != SCRIPT_GREEK && script != SCRIPT_CYRILLIC &&
                           script != SCRIPT_COMMON;
    if (is_letter && is_other_script) flags |= RECORD_IS_OTHER_SCRIPT_LETTER;

    // cluster_next answers for ASCII without the tables, and never looks behind a printable ASCII
    // character that is followed by another ASCII character.
    bool is_printable_ascii = code_point >= 0x20 && code_point < 0x7F;
    if (is_printable_ascii && (break_class != BreakClass::Other || (flags & ~RECORD_IS_EMOJI) != 0)) {
        *problem = "a printable ASCII character is no longer a plain narrow character";
        return false;
    }

    uint32_t code_point_class = (uint32_t)code_point_class_compute(code_point);
    ASSERT((uint32_t)break_class <= RECORD_BREAK_CLASS_MASK && code_point_class <= RECORD_CODE_POINT_CLASS_MASK);
    *record = (uint16_t)((uint32_t)break_class | flags | (code_point_class << RECORD_CODE_POINT_CLASS_SHIFT));
    return true;
}

// Appends `count` values to `pool` unless an equal group of values was added before, and returns
// the index of the group's first value. `index` maps the hash of a group to that index.
static uint32_t pool_add_group(Array<uint16_t> *pool, HashIndex *index, const uint16_t *values, uint32_t count) {
    uint64_t key = hash_bytes((const uint8_t *)values, count * sizeof(uint16_t));
    HashProbe probe;
    uint32_t first = hash_index_first(index, key, &probe);
    while (first != INVALID_INDEX) {
        if (memcmp(pool->items + first, values, count * sizeof(uint16_t)) == 0) return first;
        first = hash_index_next(index, key, &probe);
    }
    first = (uint32_t)pool->count;
    uint16_t *added = array_append(pool, count);
    ASSERT(added != nullptr);
    memcpy(added, values, count * sizeof(uint16_t));
    bool is_inserted = hash_index_insert(index, key, first);
    ASSERT(is_inserted);
    return first;
}

static void table_write(FILE *file, const char *type_name, const char *name, const uint16_t *values, uint64_t count,
                        bool is_hexadecimal) {
    constexpr uint64_t VALUES_PER_LINE = 16;
    fprintf(file, "static const %s %s[%llu] = {", type_name, name, (unsigned long long)count);
    for (uint64_t index = 0; index < count; index += 1) {
        fprintf(file, index % VALUES_PER_LINE == 0 ? "\n    " : " ");
        fprintf(file, is_hexadecimal ? "0x%04X," : "%u,", (uint32_t)values[index]);
    }
    fprintf(file, "\n};\n");
}

int32_t main(int32_t argument_count, char **arguments) {
    if (argument_count != 2) {
        fprintf(stderr, "usage: generate_unicode_tables <output file>\n");
        return 2;
    }
    const char *output_path = arguments[1];
    if (!script_codes_are_valid()) {
        fprintf(stderr, "generate_unicode_tables: the script codes of this ICU are not the ones this program knows\n");
        return 1;
    }

    Array<uint16_t> code_point_records = array_create<uint16_t>(UNICODE_CODE_POINT_COUNT);
    for (uint32_t code_point = 0; code_point < UNICODE_CODE_POINT_COUNT; code_point += 1) {
        const char *problem = nullptr;
        if (!record_compute(code_point, array_append(&code_point_records), &problem)) {
            fprintf(stderr, "generate_unicode_tables: U+%04X: %s\n", code_point, problem);
            return 1;
        }
    }

    constexpr uint32_t RUN_COUNT = UNICODE_CODE_POINT_COUNT >> UNICODE_RUN_SHIFT;
    constexpr uint32_t BLOCK_COUNT = UNICODE_CODE_POINT_COUNT >> UNICODE_BLOCK_SHIFT;
    Array<uint16_t> records = array_create<uint16_t>(UNICODE_CODE_POINT_COUNT);
    Array<uint16_t> all_run_indices = array_create<uint16_t>(RUN_COUNT);
    Array<uint16_t> run_indices = array_create<uint16_t>(RUN_COUNT);
    Array<uint16_t> block_indices = array_create<uint16_t>(BLOCK_COUNT);
    HashIndex run_index = hash_index_create(RUN_COUNT);
    HashIndex block_index = hash_index_create(BLOCK_COUNT);

    for (uint32_t run = 0; run < RUN_COUNT; run += 1) {
        const uint16_t *run_records = code_point_records.items + run * UNICODE_RUN_RECORD_COUNT;
        uint32_t first_record = pool_add_group(&records, &run_index, run_records, UNICODE_RUN_RECORD_COUNT);
        if (first_record > UINT16_MAX) {
            fprintf(stderr, "generate_unicode_tables: more records than a 16-bit index reaches\n");
            return 1;
        }
        *array_append(&all_run_indices) = (uint16_t)first_record;
    }
    for (uint32_t block = 0; block < BLOCK_COUNT; block += 1) {
        const uint16_t *block_runs = all_run_indices.items + block * UNICODE_BLOCK_RUN_COUNT;
        uint32_t first_run = pool_add_group(&run_indices, &block_index, block_runs, UNICODE_BLOCK_RUN_COUNT);
        if (first_run / UNICODE_BLOCK_RUN_COUNT > UINT8_MAX) {
            fprintf(stderr, "generate_unicode_tables: more distinct blocks than an 8-bit index reaches\n");
            return 1;
        }
        *array_append(&block_indices) = (uint16_t)(first_run / UNICODE_BLOCK_RUN_COUNT);
    }

    uint64_t table_size = block_indices.count * sizeof(uint8_t) + run_indices.count * sizeof(uint16_t) +
                          records.count * sizeof(uint16_t);
    if (table_size > TABLE_SIZE_LIMIT) {
        fprintf(stderr, "generate_unicode_tables: the tables would take %llu bytes, more than the %llu allowed\n",
                (unsigned long long)table_size, (unsigned long long)TABLE_SIZE_LIMIT);
        return 1;
    }

    UVersionInfo unicode_version;
    u_getUnicodeVersion(unicode_version);
    uint32_t version_major = unicode_version[0];
    uint32_t version_minor = unicode_version[1];

    // The file is written under another name and then takes the place of the old one in one step, so
    // that a failure leaves the checked-in tables as they were.
    char partial_path[PATH_SIZE_LIMIT];
    int32_t partial_path_size = snprintf(partial_path, sizeof(partial_path), "%s.partial", output_path);
    if (partial_path_size < 0 || (uint64_t)partial_path_size >= sizeof(partial_path)) {
        fprintf(stderr, "generate_unicode_tables: the path %s is too long\n", output_path);
        return 1;
    }
    FILE *file = fopen(partial_path, "w");
    if (file == nullptr) {
        fprintf(stderr, "generate_unicode_tables: cannot write %s\n", partial_path);
        return 1;
    }
    fprintf(file, "// Written by tools/generate_unicode_tables.cpp; do not edit. The layout of the tables is\n");
    fprintf(file, "// described in text/unicode_record.h.\n");
    fprintf(file, "//\n");
    fprintf(file, "// Unicode %u.%u, as the ICU library of macOS has it. To regenerate, for example when an\n",
            version_major, version_minor);
    fprintf(file, "// update of macOS brings a new Unicode version:\n");
    fprintf(file, "//\n");
    fprintf(file, "//     cmake --build <build directory> --target unicode_tables\n");
    fprintf(file, "//\n");
    fprintf(file, "// The three tables take %llu bytes.\n\n", (unsigned long long)table_size);
    fprintf(file, "const uint32_t UNICODE_VERSION_MAJOR = %u;\n", version_major);
    fprintf(file, "const uint32_t UNICODE_VERSION_MINOR = %u;\n\n", version_minor);
    table_write(file, "uint8_t", "UNICODE_BLOCK_INDICES", block_indices.items, block_indices.count, false);
    fprintf(file, "\n");
    table_write(file, "uint16_t", "UNICODE_RUN_INDICES", run_indices.items, run_indices.count, false);
    fprintf(file, "\n");
    table_write(file, "uint16_t", "UNICODE_RECORDS", records.items, records.count, true);
    bool is_written = ferror(file) == 0;
    if (fclose(file) != 0) is_written = false;
    if (is_written && rename(partial_path, output_path) != 0) is_written = false;
    if (!is_written) {
        remove(partial_path);
        fprintf(stderr, "generate_unicode_tables: writing %s failed\n", output_path);
        return 1;
    }

    uint64_t block_count = run_indices.count / UNICODE_BLOCK_RUN_COUNT;
    uint64_t run_count = records.count / UNICODE_RUN_RECORD_COUNT;
    printf("Unicode %u.%u: %llu blocks, %llu runs, %llu bytes\n", version_major, version_minor,
           (unsigned long long)block_count, (unsigned long long)run_count, (unsigned long long)table_size);
    return 0;
}
