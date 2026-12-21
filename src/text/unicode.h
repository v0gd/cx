#pragma once

#include "base/base.h"

// Text is laid out and navigated in clusters. Unicode properties come from tables generated from
// the ICU library of the macOS SDK by tools/generate_unicode_tables.cpp (checked in as
// src/text/unicode_tables.inc), so nothing is computed at startup.

enum struct ClusterKind : uint8_t {
    Text,          // an extended grapheme cluster (UAX #29), drawn with the font
    Tab,           // U+0009
    Control,       // another C0 control, DEL, or a C1 control (U+0080..U+009F); drawn as an escape
    InvalidByte,   // one byte that is not part of valid UTF-8; drawn as an escape
    Invisible,     // a code point that would leave no mark on screen: zero-width and bidirectional
                   // formatting characters, line and paragraph separators; drawn as an escape
};

struct Cluster {
    uint32_t size;         // bytes, at least 1
    uint32_t code_point;   // the first code point; for InvalidByte the value of the byte
    uint8_t cell_count;    // 0 for Tab, whose width depends on its column; otherwise 1 or more
    ClusterKind kind;
};

// A grapheme cluster longer than this is cut; the remaining marks form further clusters. This bounds
// the work per cluster for input such as a base letter followed by a million combining marks.
constexpr uint32_t CLUSTER_SIZE_LIMIT = 64;

// The cluster that starts at data[0]; `available_size` is at least 1.
//
// Cell counts of Text clusters depend only on Unicode properties, never on a font: 2 for East Asian
// Wide and Fullwidth characters and for emoji shown in emoji presentation (including flags, keycaps
// and ZWJ sequences), 1 for everything else.
//
// Escapes are drawn as uppercase hexadecimal digits, one per cell: 2 digits for Control and
// InvalidByte, 4 for Invisible up to U+FFFF and 6 above.
//
// U+200C and U+200D directly after an ASCII character, and any Invisible code point that does not
// extend a preceding cluster, are clusters of their own: text that hides characters inside
// identifiers must look different from text that does not.
//
// "\n" and "\r" are Control clusters like any other; code that lays out lines excludes the line
// terminator before iterating.
Cluster cluster_next(const uint8_t *data, uint64_t available_size);

// The start offset of the cluster that ends at `offset`, for moving backwards through `text`
// (a line or segment without its terminator). `offset` is in (0, text.size].
// Agrees with iterating cluster_next from the start of `text` whenever a certain cluster boundary
// exists within CLUSTER_LOOKBEHIND_LIMIT bytes before `offset`; otherwise it still returns an offset
// at which utf8_decode begins a step. Never reads more than CLUSTER_LOOKBEHIND_LIMIT bytes.
constexpr uint64_t CLUSTER_LOOKBEHIND_LIMIT = 256;
uint64_t cluster_start_before(String text, uint64_t offset);

// The digits an escape cluster is drawn as. `digits` has room for 6 bytes; returns cluster.cell_count.
uint32_t cluster_escape_digits(Cluster cluster, uint8_t *digits);

enum struct CharacterClass : uint8_t {
    Whitespace,    // space, tab and Unicode space separators
    Word,          // letters, marks, digits and connector punctuation such as '_'
    Punctuation,   // everything else, including INVALID_CODE_POINT
};

// For moving and selecting by word.
CharacterClass unicode_character_class(uint32_t code_point);
