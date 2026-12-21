#pragma once

#include "base/base.h"
#include "text/document.h"

// Literal search in a document. The caller chooses the range, which is how a search over a huge
// document is cut into steps. Each call costs O(range size + pattern size) for every input,
// including a pattern and a text that consist of one repeated byte, and uses no memory beyond a
// fixed amount of stack; the matcher is written for that bound (string_find does not meet it).
// A call uses about 81 KB of stack, and 86 KB in a debug build, whatever the pattern and the range
// are. A thread started with default attributes has 512 KB.
//
// Every call prepares the pattern anew, at about 4 ns per byte of it (0.25 ms at the size limit). On
// an M3 Max ordinary text is then passed at 4 to 20 GB per second (forward and case-sensitive is the
// fastest, backward and ignoring case the slowest), and the slowest inputs, which have a candidate
// for a match at every offset and a match condition that refuses each one, at 100 to 150 MB per
// second. Where the pieces of the document are one byte each, every search copies piece by piece:
// ordinary text is then passed at about 150 MB per second and the slowest inputs at 60.

constexpr uint64_t SEARCH_PATTERN_SIZE_LIMIT = 64 * 1024;

struct SearchOptions {
    bool is_case_sensitive;   // when false, ASCII letters match either case; other bytes must be equal
    // If the first code point of the pattern is of class Word (text/unicode.h), the code point
    // before the match is not; if the last code point of the pattern is of class Word, the code
    // point after the match is not. The start and the end of the document count as not of class
    // Word, and so does a byte that is not valid UTF-8, in the pattern as in the document.
    bool is_whole_word;
};

// The first match that starts in [start_offset, end_offset), or INVALID_OFFSET. A match may extend
// past end_offset. `pattern` may hold any bytes; one that is empty or longer than
// SEARCH_PATTERN_SIZE_LIMIT matches nowhere. The range may be empty, also with start_offset above
// end_offset, and may reach past the end of the document.
//
// A match is reported only if its start and its end are offsets at which utf8_decode begins a step
// in the document, so a pattern that is not valid UTF-8 never matches inside a code point. A match
// may still start or end inside a cluster or between '\r' and '\n'; the caller decides what a
// selection or a replacement does with that.
uint64_t document_search_forward(const Document *document, String pattern, SearchOptions options, uint64_t start_offset,
                                 uint64_t end_offset);
// The last match that starts in [start_offset, end_offset), or INVALID_OFFSET.
uint64_t document_search_backward(const Document *document, String pattern, SearchOptions options, uint64_t start_offset,
                                  uint64_t end_offset);

// Where a search stands in the piece list of a snapshot: at a piece, and at the offset of the
// document at which that piece starts. A zero-filled position stands at the start. The caller keeps
// one position for a sequence of calls on one snapshot and uses it for no other snapshot.
//
// A call that searches ASSERTs that a position which has left the start was last used with a
// snapshot of the same pieces, that is, of the same document at the same change_sequence; this
// costs two comparisons. A position at the start is good for every snapshot, and a call that
// returns before it searches does not look at the position. Documents are told apart by the address
// of their added store, so the check misses one case: a document created at the address of the
// position's document, after that one was destroyed, which stands at the same change_sequence.
struct DocumentSnapshotSearchPosition {
    uint64_t piece_index;
    uint64_t piece_offset;
    // Of the snapshot that the last call that searched was given.
    const uint8_t *snapshot_added_data;
    uint64_t snapshot_change_sequence;
};

// The search of a job, which reads a document only through a snapshot: all matches of a range in
// one pass, as replacing all of them needs it. Finds the matches that start in
// [start_offset, end_offset) in ascending order, each one starting at or behind the end of the one
// before it: the first match of the range, then the first one that does not overlap it, and so on.
// What a match is, and what the pattern and the range may be, is as for document_search_forward.
//
// Writes the offsets of at most `match_capacity` matches to `match_offsets` and returns how many it
// wrote. `*next_offset` is where the caller goes on, with the rest of this range or with a range
// behind it: the end of the last match when the call wrote `match_capacity` matches. Otherwise the
// range holds no further match, and it is `end_offset`, or the end of the last match where that
// lies behind `end_offset`, so that a caller who cuts a range in two gets no match that overlaps
// one it has. It is never in front of `start_offset`: with a `match_capacity` of 0 or an empty range
// nothing is searched and it is `start_offset`.
//
// A call moves `position` from where it stands to the pieces of its range, forwards or backwards.
// It costs O(range size + pattern size + pieces passed by the position) for every input and uses
// the stack of document_search_forward and no other memory. The pattern is prepared once per call.
// Ordinary text with few matches is passed at the speed of document_search_forward. On an M3 Max a
// match costs 4 ns where every second byte starts one, and 15 ns for every "e" of ordinary text
// (one byte in twelve, 0.7 GB per second), which is why a job collects matches with this function
// and not with one call of document_search_forward per match.
uint32_t document_snapshot_search_matches(const DocumentSnapshot *snapshot, String pattern, SearchOptions options,
                                          uint64_t start_offset, uint64_t end_offset,
                                          DocumentSnapshotSearchPosition *position, uint64_t *match_offsets,
                                          uint32_t match_capacity, uint64_t *next_offset);
