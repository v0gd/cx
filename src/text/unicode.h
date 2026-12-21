#pragma once

#include "base/base.h"

// Text is laid out and navigated in clusters. Unicode properties come from tables that
// tools/generate_unicode_tables.cpp writes into src/text/unicode_tables.inc (checked in), so nothing
// is computed at startup. The generator reads them through unicode/uchar.h from the ICU of the macOS
// it runs on and records that Unicode version.
extern const uint32_t UNICODE_VERSION_MAJOR;
extern const uint32_t UNICODE_VERSION_MINOR;

enum struct ClusterKind : uint8_t {
    Text,           // an extended grapheme cluster (UAX #29), drawn with the font
    TabCharacter,   // U+0009
    ControlCode,    // another C0 control, DEL, or a C1 control (U+0080..U+009F); drawn as an escape
    InvalidByte,    // one byte that is not part of valid UTF-8; drawn as an escape
    Invisible,      // one code point that would leave no mark on screen; drawn as an escape
};

struct Cluster {
    uint32_t size;         // bytes, at least 1
    uint32_t code_point;   // the first code point; for InvalidByte the value of the byte, which is not
                           // a code point and must not be passed to code_point_class
    uint8_t cell_count;    // 0 for TabCharacter, whose width depends on its cell; otherwise 1 or more
    ClusterKind kind;
};

// A cluster that would be longer ends at the last code point boundary within the limit; what follows
// forms further clusters. This bounds the work per cluster for input such as a letter followed by a
// million combining marks. A U+200D that only rule GB11 keeps inside a Text cluster (see
// cluster_next) is never the last code point of one: when the pictograph it joins to does not fit,
// the cluster ends in front of the joiner, which is then an Invisible cluster of its own, because a
// joiner that joins nothing must not be hidden.
constexpr uint32_t CLUSTER_SIZE_LIMIT = 64;

// The cluster that starts at data[0]; `available_size` is at least 1. "\n" and "\r" are ControlCode
// clusters like any other; code that lays out lines excludes the line terminator before iterating.
// A call reads at most CLUSTER_SIZE_LIMIT + 4 bytes, and that bounds its cost: the cluster and up
// to 4 bytes behind it, or 7 when U+200D follows it. A caller that passes only the first
// CLUSTER_SIZE_LIMIT + 4 bytes of a longer text gets the same cluster.
//
// Invisible code points are: Default_Ignorable_Code_Point; general category Zl or Zp; general
// category Cf unless Grapheme_Cluster_Break is Prepend; Noncharacter_Code_Point; general category Zs
// except U+0020 and U+3000. An Invisible code point is a cluster of its own, exactly one code point
// long (what follows starts a new cluster), so that text which hides characters looks different
// from text that does not. Only these stay inside a Text cluster:
//   - U+FE0E or U+FE0F directly after a code point with the Emoji property;
//   - U+200D where rule GB11 of UAX #29 applies (between two Extended_Pictographic code points) and
//     CLUSTER_SIZE_LIMIT leaves room for the second of them;
//   - tag characters U+E0020..U+E007F in a cluster that starts with U+1F3F4;
//   - U+200C, U+200D, U+034F, variation selectors, U+180B..U+180D, U+180F and U+17B4..U+17B5 in a
//     cluster whose first code point is a letter (general category L) of a script other than Latin,
//     Greek, Cyrillic and Common.
//
// The cell count of a Text cluster depends only on Unicode properties, never on a font. It is 2 when
// any of its code points has East_Asian_Width W or F, or its first code point is a regional
// indicator, or it contains U+FE0F directly after a code point with the Emoji property, or it
// contains U+200D directly followed by an Extended_Pictographic code point. Otherwise it is 1;
// U+FE0E never reduces it.
//
// An escape is drawn as uppercase hexadecimal digits, one per cell: 2 digits exactly when the
// cluster is a single byte (C0 control, DEL, InvalidByte), 4 for C1 controls and for Invisible code
// points up to U+FFFF, 6 above.
Cluster cluster_next(const uint8_t *data, uint64_t available_size);

// The cluster boundaries of `text` are 0, text.size and every offset at which iterating cluster_next
// from offset 0 starts a cluster. `text` is one segment (view/layout.h) without its line terminator,
// never a longer line.
//
// The largest boundary below `offset`, which is any offset in (0, text.size], including one inside a
// cluster or inside a UTF-8 sequence.
uint64_t cluster_start_before(String text, uint64_t offset);
// The largest boundary at or below `offset`, which is any offset in [0, text.size]. This is where a
// selection end goes that an edit or a search match left inside a cluster.
uint64_t cluster_start_at_or_before(String text, uint64_t offset);
// Both are exact for every input. They cost a few bytes of lookbehind for ordinary text and
// O(text.size) at worst.
//
// For a caller that bounds its work: a boundary at or below `offset`, which is any offset in
// [0, text.size], from which iterating cluster_next reaches the largest boundary at or below
// `offset`. It is found by looking back from `offset`, and the result is INVALID_OFFSET when the
// text does not tell where a cluster starts within `lookbehind_limit` bytes in front of the UTF-8
// sequence `offset` is in. O(minimum(lookbehind_limit, text.size)); the result is at most
// lookbehind_limit + 3 below `offset`.
uint64_t cluster_certain_start_at_or_before(String text, uint64_t offset, uint64_t lookbehind_limit);

// Writes the digits an escape cluster is drawn as and returns their count, which is
// cluster.cell_count. Returns 0 and writes nothing when `capacity` is smaller than that count; a
// capacity of 6 holds the digits of every escape.
uint32_t cluster_write_escape_digits(Cluster cluster, uint8_t *digits, uint64_t capacity);

// For moving and selecting by word.
enum struct CodePointClass : uint8_t {
    Whitespace,    // code points with the White_Space property
    Word,          // general categories L, M and N, and connector punctuation (Pc) such as '_'
    Punctuation,   // everything else, including INVALID_CODE_POINT
};

CodePointClass code_point_class(uint32_t code_point);
// TabCharacter is Whitespace, ControlCode and InvalidByte are Punctuation; any other cluster has the
// class of its first code point.
CodePointClass cluster_class(Cluster cluster);
