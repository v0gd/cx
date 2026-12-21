#pragma once

#include "base/base.h"
#include "base/memory.h"

// Compares the base version of a file with the document, in three steps of decreasing scope:
//   diff_lines       which runs of lines differ (hunks), from one hash per line;
//   diff_pair_lines  which removed line of a hunk became which added line;
//   diff_intraline   which bytes changed within such a pair.
// Only diff_lines sees the whole file; the other two run on demand for the hunks that are on screen.
// Everything is deterministic and bounded by an explicit limit instead of by time.

// A maximal run of lines that differ. Between two hunks at least one line is equal on both sides.
struct DiffHunk {
    uint64_t base_first_line;
    uint64_t base_line_count;        // 0 for a pure insertion
    // First document line of the hunk. For a pure removal: the document line the removed lines
    // stand in front of, which is the document's line count when they were at its end.
    uint64_t document_first_line;
    uint64_t document_line_count;    // 0 for a pure removal
};

// Computes the hunks that turn the base lines into the document lines. Lines are equal exactly when
// their hashes are equal (text/line_hash.h).
//
// The result favours hunks a person would recognise (anchored on lines that are rare on both sides)
// over the mathematically shortest edit script.
//
// `work_limit` bounds the effort in units of roughly one line comparison; memory is
// O(base_line_count + document_line_count) from `scratch`, which is rewound before returning.
// When the limit runs out, or `hunks` or `scratch` is full, every region not yet resolved is
// reported as one hunk that replaces all its base lines with all its document lines, and the
// function returns false: the hunks are still a correct description of the difference, only coarser.
bool diff_lines(const uint64_t *base_hashes, uint64_t base_line_count, const uint64_t *document_hashes,
                uint64_t document_line_count, uint64_t work_limit, Array<DiffHunk> *hunks, Arena *scratch);

// Hunks with more lines than this on either side are not paired.
constexpr uint32_t DIFF_PAIRING_LINE_LIMIT = 256;
// Lines longer than this are compared by their common prefix and suffix only.
constexpr uint32_t DIFF_INTRALINE_SIZE_LIMIT = 16 * 1024;

struct DiffLinePair {
    uint32_t base_line;       // index within the hunk's base lines
    uint32_t document_line;   // index within the hunk's document lines
};

// Decides which removed lines of one hunk are the old form of which added lines, so that the two
// can be compared byte by byte. `pairs` has room for the smaller of the two line counts; returns
// the number written. Pairs ascend in both members. A line that resembles no line on the other
// side stays unpaired: it was simply removed or added.
uint32_t diff_pair_lines(const String *base_lines, uint32_t base_line_count, const String *document_lines,
                         uint32_t document_line_count, DiffLinePair *pairs, Arena *scratch);

struct ByteRange {
    uint32_t start_offset;
    uint32_t size;
};

struct IntralineDiff {
    ByteRange *base_ranges;       // bytes of the base line that are not in the document line
    uint32_t base_range_count;
    ByteRange *document_ranges;   // bytes of the document line that are not in the base line
    uint32_t document_range_count;
};

// The differing parts of two paired lines, allocated in `arena`. Ranges ascend, do not touch each
// other and never split a UTF-8 sequence.
//
// The lines are compared as words, numbers, whitespace runs and single symbols first; a word that was
// replaced by a similar word is then narrowed to the characters that changed, so renaming `count` to
// `item_count` marks "item_" and nothing else. When the lines have too little in common for marks to
// mean anything, both lines are returned as a single range each.
IntralineDiff diff_intraline(String base_line, String document_line, Arena *arena);
