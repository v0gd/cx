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
//
// The lines of a diff are those of git, for hunks and for everything that is made from them (ghost
// rows, markers, emphasis, counts): a text is a sequence of lines that each end with a newline, and
// what follows its last newline is a line only when it is not empty. So the empty last line of a
// text, the place behind its final newline, is no line of a diff: it is in no hunk and is never
// marked. A last line without a newline is a line, and it differs from a line of the same content
// that has its newline: where one of two texts ends with a newline and the other does not, their
// last lines are in a hunk even when their content is equal. Line numbers are those of the texts
// (text/document.h), which count the same lines from 0.
struct DiffHunk {
    uint64_t base_first_line;
    uint64_t base_line_count;        // 0 when the hunk only adds lines
    // First document line of the hunk. For a hunk that only removes lines: the document line the
    // removed lines stand in front of, which is the empty last line of the document when they were
    // at its end, and line 0 of an empty document.
    uint64_t document_first_line;
    uint64_t document_line_count;    // 0 when the hunk only removes lines
};

constexpr uint64_t DIFF_SCRATCH_SIZE_PER_LINE = 32;
// A side that has more lines than this between the common prefix and the common suffix of the two
// sides is not looked into: diff_lines reports everything between them as one hunk.
constexpr uint64_t DIFF_LINES_LINE_LIMIT = 1ull << 30;
// When a shortest edit script changes at most this many lines, removed and added lines counted
// together, diff_lines reports such a script.
constexpr uint64_t DIFF_LINES_SHORT_SCRIPT_LINE_COUNT = 128;

// Computes the hunks that turn the base lines into the document lines and appends them to `hunks`,
// ascending. Lines are equal exactly when their hashes are equal (text/line_hash.h); the caller
// passes no hash for an empty last line and gives a last line without a newline a hash that no
// line with a newline has. The line numbers in the hunks count from the first hash of each array.
//
// The result favours hunks a person would recognise (anchored on lines that are rare on both sides)
// over the mathematically shortest edit script, except for small differences
// (DIFF_LINES_SHORT_SCRIPT_LINE_COUNT). A hunk with lines of one side only stands as far down as it
// can: unless the call was cancelled, the line behind it never equals its first line.
//
// Cost: O(base_line_count + document_line_count) for passes every call makes, in which equal lines
// are grouped before anything is looked up, so a file of identical lines is the cheapest input and
// not the worst. `work_limit` bounds the work beyond those passes, in units of about one line
// comparison; without a limit that work is O((base_line_count + document_line_count)^2) in the
// worst case, because a region of differing lines without a rare line is then searched for a
// shortest edit script however long that is. Needs at most DIFF_SCRATCH_SIZE_PER_LINE bytes of
// `scratch` per line of either side; `scratch` is rewound before returning.
//
// The work limit is spread over the lines, so that a region of differing lines that uses the limit
// up does not leave the regions behind it unresolved: a region can use its share and what the
// lines above it have left of theirs, and what is left at the end goes to the regions that needed
// more, from the top. In a region without a rare line the limit also decides how far the search
// for a short script looks ahead before it settles for the best point found: with less work the
// hunks there have more lines than those of a shortest script, and where even the shortest
// look-ahead costs more than the share of the region, the lines the search did not reach stay one
// hunk.
//
// When the work limit runs out, `scratch` is too small, `hunks` is full, the job is cancelled, a
// side is beyond DIFF_LINES_LINE_LIMIT or the hashes are so far from evenly spread that grouping
// them would not stay linear, every region not yet resolved is reported as one hunk that replaces
// all its base lines with all its document lines (the last hunk is extended when `hunks` has no
// room for another), and the function returns false: the hunks are still a correct description of
// the difference, only coarser. It returns false as well when every region was resolved but a
// search was cut short for lack of work: true means that the hunks are those of a call without a
// work limit. A cancelled call may report regions it had resolved as one hunk too, so that it
// returns at once. `hunks` has room for at least one hunk; `control` may be null.
bool diff_lines(const uint64_t *base_hashes, uint64_t base_line_count, const uint64_t *document_hashes,
                uint64_t document_line_count, uint64_t work_limit, Arena *scratch, Array<DiffHunk> *hunks,
                JobControl *control);

// Carries hunks across one document change (the three line values of a DocumentChange; call once
// per change, in order), so that they stay a correct, possibly coarser description of the
// difference until the next diff_lines result.
//
// Hunks behind the change move with their lines. The document lines the change replaced count as
// differing from now on: they, every hunk they touch and the base lines facing them become one hunk
// whose document lines are [first_line, first_line + inserted_newline_count] and the document lines
// of those hunks. A hunk touches lines when no equal line lies between them. Hunks stay ascending
// and separated by at least one equal line.
//
// O(log hunks), plus O(hunks) when the line count or the number of hunks changes. Returns false,
// leaving the hunks as they were, when `hunks` is full or the line numbers exceed 64 bits; the
// caller then clears it and waits for the next diff_lines result.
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
// Two lines resemble each other when they share at least half of the trigrams of the one that has
// fewer: the trigrams of a line's bytes other than spaces and tab characters, with its start and
// its end counting as two bytes each, as estimated from a signature of 1024 bits per line. A pair
// of such lines counts for the trigrams that the line with fewer of them shares, less those it
// does not share: a line goes to the line it equals rather than to one it merely resembles. Of all
// ascending sets of pairs the one that counts for the most is returned; of more than
// `pair_capacity` pairs, the first ones. A blank line, which has no such bytes, is paired only with
// a blank line, and only where that takes no pair from lines that resemble each other. Nothing is
// paired when a side has more than DIFF_PAIRING_LINE_LIMIT lines.
//
// Worst case O((base_line_count + document_line_count) * DIFF_PAIRING_LINE_SIZE_LIMIT +
// base_line_count * document_line_count): at the limits 256 KB of text and 65,536 scores, below a
// millisecond. Needs at most DIFF_PAIRING_SCRATCH_SIZE bytes of `scratch`, which is rewound before
// returning; when `scratch` has less than the call needs, nothing is paired.
uint32_t diff_pair_lines(const String *base_lines, uint32_t base_line_count, const String *document_lines,
                         uint32_t document_line_count, Arena *scratch, DiffLinePair *pairs, uint32_t pair_capacity);

// Neither line passed to diff_intraline is longer than this; the caller shows longer lines as
// changed as a whole.
constexpr uint32_t DIFF_INTRALINE_SIZE_LIMIT = 16 * 1024;
// Token comparisons per diff_intraline call, about 0.25 ms; with the tokens of two lines at the
// size limit cut and looked up before, a call takes up to about 0.4 ms. When the comparisons are
// used up, the lines are taken to share nothing but their common prefix and their common suffix.
constexpr uint32_t DIFF_INTRALINE_WORK_LIMIT = 1u << 17;
// Free bytes of `arena` that are always enough for one diff_intraline call: its working memory,
// which it rewinds before returning, and the ranges.
constexpr uint64_t DIFF_INTRALINE_ARENA_SIZE = 2ull << 20;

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
// each other; without them the two lines are the same bytes. Returns false, with no ranges and
// `arena` as it was, when `arena` is full (it also provides the working memory of the call) or a
// line is 4 GB or larger.
//
// The lines are compared as tokens first. A word is a maximal run of ASCII letters and bytes of
// 0x80..0xDF, with ASCII digits allowed after its first byte, that ends in front of an uppercase
// letter which follows a lowercase one: the parts of `lineCount` and of `line_count` are words of
// their own. A number is a maximal run of ASCII digits elsewhere; a whitespace run is a maximal run
// of spaces and tab characters; a byte of 0xE0 and above is one token with the bytes of 0x80..0xBF
// that follow it, so that text written without spaces (Chinese, Japanese) is compared character by
// character; every other byte, '_' included, is a token of its own. Renaming `count` to
// `item_count` marks "item_" and nothing else.
//
// A token that was replaced by a similar one is then narrowed to the code points that changed:
// only what lies between their common start and their common end is marked. A whitespace run is
// similar to every other one. Two words, or two numbers, are similar when the code points they
// share at their start and at their end are more than half of the longer one: `getValue` to
// `getValues` marks "s", 1000000 to 10000000 marks one "0", `first` to `last` and `i` to `index`
// mark both words. Where several tokens were replaced by several, the tokens at the start of the
// two runs, and those at their end, are narrowed for as long as they pair off as similar ones.
// A range never starts or ends at a byte in 0x80..0xBF that follows a byte of 0x80 or above, so it
// does not split a UTF-8 sequence. It may cover part of a cluster (a changed combining mark, one
// regional indicator of a flag); the caller emphasizes every cluster a range overlaps.
//
// When the lines have too little in common for marks to mean anything, each line that is not empty
// is returned as a single range: that is when the tokens found unchanged or narrowed, whitespace
// runs not counted, are fewer than half of the tokens of the line that has fewer of them. The same
// is returned, without a look at the bytes, when a line is above DIFF_INTRALINE_SIZE_LIMIT. Worst
// case O(DIFF_INTRALINE_SIZE_LIMIT + DIFF_INTRALINE_WORK_LIMIT).
bool diff_intraline(String base_line, String document_line, Arena *arena, IntralineDiff *diff);
