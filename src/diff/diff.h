#pragma once

#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"

// Compares the base version of a file with the document, in three steps of decreasing scope:
//   diff_lines       which runs of lines differ (hunks), from one hash per line;
//   diff_pair_lines  which base line of a hunk became which document line;
//   diff_intraline   which bytes changed within such a pair.
// Only diff_lines sees the whole file and runs in a job; the other two run on the main loop thread for
// the hunks that are on screen. Everything is deterministic, and each call is bounded by a stated
// limit instead of by time.

// A maximal run of lines that differ. Between two hunks at least one line is equal on both sides.
struct DiffHunk {
    uint64_t base_first_line;
    uint64_t base_line_count;        // 0 when the hunk only adds lines
    // First document line of the hunk. For a hunk that only removes lines: the document line the
    // removed lines stand in front of, which is the document's line count when they were at its end.
    uint64_t document_first_line;
    uint64_t document_line_count;    // 0 when the hunk only removes lines
};

constexpr uint64_t DIFF_SCRATCH_SIZE_PER_LINE = 32;

// Computes the hunks that turn the base lines into the document lines and appends them to `hunks`,
// ascending. Lines are equal exactly when their hashes are equal (text/line_hash.h). The line
// numbers in the hunks count from the first hash of each array.
//
// The result favours hunks a person would recognise (anchored on lines that are rare on both sides)
// over the mathematically shortest edit script.
//
// Cost: O(base_line_count + document_line_count) for passes every call makes, in which equal lines
// are grouped before anything is looked up, so a file of identical lines is the cheapest input and
// not the worst. `work_limit` bounds the work beyond those passes, in units of about one line
// comparison. Needs at most DIFF_SCRATCH_SIZE_PER_LINE bytes of `scratch` per line of either side;
// `scratch` is rewound before returning.
//
// When the work limit runs out, `scratch` is too small, `hunks` is full or the job is cancelled,
// every region not yet resolved is reported as one hunk that replaces all its base lines with all
// its document lines (the last hunk is extended when `hunks` has no room for another), and the
// function returns false: the hunks are still a correct description of the difference, only
// coarser. `hunks` has room for at least one hunk; `control` may be null.
bool diff_lines(const uint64_t *base_hashes, uint64_t base_line_count, const uint64_t *document_hashes,
                uint64_t document_line_count, uint64_t work_limit, Arena *scratch, Array<DiffHunk> *hunks, JobControl *control);

// Carries hunks across one document change (the three line values of a DocumentChange; call once
// per change, in order), so that they stay a correct, possibly coarser description of the
// difference until the next diff_lines result.
//
// Hunks behind the change move with their lines. The document lines the change replaced count as
// differing from now on: they, every hunk they touch and the base lines facing them become one hunk
// whose document lines are [first_line, first_line + inserted_newline_count]. Hunks stay ascending
// and separated by at least one equal line.
//
// O(log hunks), plus O(hunks) when the line count changes or a hunk is added. Returns false when
// `hunks` is full; the caller then clears it and waits for the next diff_lines result.
bool diff_hunks_apply_change(Array<DiffHunk> *hunks, uint64_t first_line, uint64_t removed_newline_count,
                             uint64_t inserted_newline_count);

// Hunks with more lines than this on either side are not paired.
constexpr uint32_t DIFF_PAIRING_LINE_LIMIT = 256;
// Pairing looks at this many leading bytes of a line; the caller passes lines cut to that size.
constexpr uint32_t DIFF_PAIRING_LINE_SIZE_LIMIT = 512;
constexpr uint64_t DIFF_PAIRING_SCRATCH_SIZE = 1ull << 20;

struct DiffLinePair {
    uint32_t base_line;       // index within the base lines of the hunk
    uint32_t document_line;   // index within the document lines of the hunk
};

// Decides which base lines of one hunk are the old form of which document lines, so that the two
// can be compared byte by byte. Writes at most `pair_capacity` pairs and returns their number.
// Pairs ascend in both members. A line that resembles no line on the other side stays unpaired: it
// was simply removed or added.
//
// Worst case O((base_line_count + document_line_count) * DIFF_PAIRING_LINE_SIZE_LIMIT +
// base_line_count * document_line_count): at the limits 256 KB of text and 65,536 scores, below a
// millisecond. Needs DIFF_PAIRING_SCRATCH_SIZE bytes of `scratch`, which is rewound before
// returning; with less, nothing is paired.
uint32_t diff_pair_lines(const String *base_lines, uint32_t base_line_count, const String *document_lines,
                         uint32_t document_line_count, Arena *scratch, DiffLinePair *pairs, uint32_t pair_capacity);

// Neither line passed to diff_intraline is longer than this; the caller shows longer lines as
// changed as a whole.
constexpr uint32_t DIFF_INTRALINE_SIZE_LIMIT = 16 * 1024;
// Token comparisons per diff_intraline call, about 0.2 ms. When they are used up, the result is the
// part between the common prefix and the common suffix of the two lines.
constexpr uint32_t DIFF_INTRALINE_WORK_LIMIT = 1u << 17;

struct ByteRange {
    uint32_t start_offset;
    uint32_t end_offset;
};

struct IntralineDiff {
    ByteRange *base_ranges;       // bytes of the base line that are not in the document line
    uint32_t base_range_count;
    ByteRange *document_ranges;   // bytes of the document line that are not in the base line
    uint32_t document_range_count;
};

// The differing parts of two paired lines, allocated in `arena`. Ranges ascend and do not touch
// each other. Returns false, with no ranges, when `arena` is full.
//
// The lines are compared as tokens first. A word is a maximal run of ASCII letters, '_' and bytes
// of 0x80 and above, with ASCII digits allowed after its first byte; a number is a maximal run of
// ASCII digits elsewhere; a whitespace run is a maximal run of spaces and tab characters; every
// other byte is a token of its own. A word that was replaced by a similar word is then narrowed to
// the code points that changed, so renaming `count` to `item_count` marks "item_" and nothing else.
// A range never starts or ends at a byte in 0x80..0xBF that follows a byte of 0x80 or above, so it
// does not split a UTF-8 sequence. It may cover part of a cluster (a changed combining mark, one
// regional indicator of a flag); the caller emphasizes every cluster a range overlaps.
//
// When the lines have too little in common for marks to mean anything, each line is returned as a
// single range. Worst case O(DIFF_INTRALINE_SIZE_LIMIT + DIFF_INTRALINE_WORK_LIMIT).
bool diff_intraline(String base_line, String document_line, Arena *arena, IntralineDiff *diff);
