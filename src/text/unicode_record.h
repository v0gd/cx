#pragma once

#include "base/base.h"

// What the tables in unicode_tables.inc hold for every code point. Shared by unicode.cpp, which
// reads the tables, and tools/generate_unicode_tables.cpp, which writes them; nothing else includes
// this file.

// Grapheme_Cluster_Break (UAX #29) with CR, LF and Control merged, and with Extend and Other split
// by Indic_Conjunct_Break and Extended_Pictographic as rules GB9c and GB11 tell them apart. The
// generator refuses a Unicode version in which some code point fits none of these.
enum struct BreakClass : uint8_t {
    Other,
    Control,
    Extend,                  // Extend with Indic_Conjunct_Break=Extend
    ExtendOutsideConjunct,   // Extend with Indic_Conjunct_Break=None
    Linker,                  // Extend with Indic_Conjunct_Break=Linker
    SpacingMark,
    Prepend,
    HangulL,
    HangulV,
    HangulT,
    HangulLV,
    HangulLVT,
    RegionalIndicator,
    ExtendedPictographic,    // Other with Extended_Pictographic
    Consonant,               // Other with Indic_Conjunct_Break=Consonant
    ZeroWidthJoiner,         // U+200D, which has Indic_Conjunct_Break=Extend
    Count,
};

// A record is 16 bits: the BreakClass, these flags, and the CodePointClass.
constexpr uint32_t RECORD_BREAK_CLASS_MASK = 0x000F;
// Invisible as text/unicode.h defines it. The four flags after it name the exceptions of that
// definition which can keep the code point inside a Text cluster; an Invisible code point with none
// of them is always a cluster of its own.
constexpr uint32_t RECORD_IS_INVISIBLE = 0x0010;
constexpr uint32_t RECORD_IS_KEPT_AFTER_EMOJI = 0x0020;           // U+FE0E, U+FE0F
constexpr uint32_t RECORD_IS_KEPT_BETWEEN_PICTOGRAPHS = 0x0040;   // U+200D
constexpr uint32_t RECORD_IS_KEPT_AFTER_FLAG = 0x0080;            // tag characters, after U+1F3F4
constexpr uint32_t RECORD_IS_KEPT_IN_OTHER_SCRIPT = 0x0100;       // U+200C and the rest of that list
constexpr uint32_t RECORD_KEPT_MASK = RECORD_IS_KEPT_AFTER_EMOJI | RECORD_IS_KEPT_BETWEEN_PICTOGRAPHS |
                                      RECORD_IS_KEPT_AFTER_FLAG | RECORD_IS_KEPT_IN_OTHER_SCRIPT;
constexpr uint32_t RECORD_IS_WIDE = 0x0200;    // East_Asian_Width W or F
constexpr uint32_t RECORD_IS_EMOJI = 0x0400;   // the Emoji property
// General category L and a script other than Latin, Greek, Cyrillic and Common.
constexpr uint32_t RECORD_IS_OTHER_SCRIPT_LETTER = 0x0800;
constexpr uint32_t RECORD_CODE_POINT_CLASS_SHIFT = 12;
constexpr uint32_t RECORD_CODE_POINT_CLASS_MASK = 0x0003;

// The tables have three stages. Code points are cut into blocks of 256 and blocks into runs of 8.
// UNICODE_BLOCK_INDICES has one entry per block: the index of a group of UNICODE_BLOCK_RUN_COUNT
// entries in UNICODE_RUN_INDICES, one per run of the block, each the index of the run's first
// record in UNICODE_RECORDS. Equal blocks and equal runs are stored once.
constexpr uint32_t UNICODE_CODE_POINT_COUNT = 0x110000;
constexpr uint32_t UNICODE_BLOCK_SHIFT = 8;
constexpr uint32_t UNICODE_RUN_SHIFT = 3;
constexpr uint32_t UNICODE_RUN_RECORD_COUNT = 1u << UNICODE_RUN_SHIFT;
constexpr uint32_t UNICODE_BLOCK_RUN_COUNT = 1u << (UNICODE_BLOCK_SHIFT - UNICODE_RUN_SHIFT);
