#pragma once

#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"
#include "text/document.h"
#include "text/search.h"

// Replace all, as a job computes it: from a snapshot of a document, a pattern and a replacement
// to a bounded list of edits that the main loop thread applies. A part of find_strip
// (app/find_strip.h), in a file of its own because it runs on a worker thread and reads nothing
// but its request.
//
// One edit per match would turn every match into pieces of the document, which holds at most
// DOCUMENT_PIECE_LIMIT of them. So matches that are close together are joined into one edit that
// covers them from the start of the first to the end of the last; its inserted text is the
// replacement, the unchanged bytes up to the next match, the replacement, and so on.
//
// Two passes over the snapshot, both with document_snapshot_search_matches in ranges of
// FIND_REPLACE_RANGE_SIZE bytes, with a look at the job control between two calls:
//   1. Counts the matches and sorts the gaps between neighbouring matches by size into a
//      histogram over powers of two. With more than FIND_REPLACE_EDIT_LIMIT matches it picks the
//      smallest gap size G, a power of two, for which joining every two matches whose gap is
//      smaller than G leaves at most FIND_REPLACE_EDIT_LIMIT edits; with fewer matches nothing is
//      joined. The histogram also gives the size of the inserted text for that choice.
//   2. Writes the edits. A gap smaller than G is still not joined when the text of the edit would
//      grow beyond FIND_REPLACE_EDIT_TEXT_SIZE bytes, so that the main loop thread can apply the
//      edits in steps of bounded size; this adds at most one edit per FIND_REPLACE_EDIT_TEXT_SIZE
//      / 2 bytes of text, and the text only becomes smaller by it.
// The matches are those document_snapshot_search_matches finds from the start of the snapshot.
//
// Cost: two searches of the snapshot at the speed text/search.h states, plus one copy of the
// inserted text. A call of the search uses about 86 KB of stack and this function 20 KB more.

constexpr uint32_t FIND_REPLACE_EDIT_LIMIT = 16384;
// The inserted text of all edits together.
constexpr uint64_t FIND_REPLACE_TEXT_SIZE_LIMIT = 1ull << 30;
constexpr uint64_t FIND_REPLACE_EDIT_TEXT_SIZE = 1ull << 20;
constexpr uint64_t FIND_REPLACE_REPLACEMENT_SIZE_LIMIT = 64 * 1024;
// The edits a plan can have: FIND_REPLACE_EDIT_LIMIT and those the text size adds.
constexpr uint32_t FIND_REPLACE_EDIT_CAPACITY =
    FIND_REPLACE_EDIT_LIMIT + (uint32_t)(FIND_REPLACE_TEXT_SIZE_LIMIT / (FIND_REPLACE_EDIT_TEXT_SIZE / 2)) + 1;
constexpr uint64_t FIND_REPLACE_RANGE_SIZE = 256 * 1024;
// What an arena needs to hold every plan: the edits and their text.
constexpr uint64_t FIND_REPLACE_ARENA_SIZE =
    FIND_REPLACE_TEXT_SIZE_LIMIT + FIND_REPLACE_EDIT_CAPACITY * sizeof(DocumentEdit) + (1ull << 20);

enum struct FindReplaceResult : uint8_t {
    Ok,
    Cancelled,
    NoMatches,
    // No gap size keeps both limits: the inserted text would be larger than
    // FIND_REPLACE_TEXT_SIZE_LIMIT, or the replacement is longer than
    // FIND_REPLACE_REPLACEMENT_SIZE_LIMIT.
    TextTooLarge,
    // The inserted text is larger than FindReplaceRequest.added_room.
    NoRoomInDocument,
    ArenaFull,
};

struct FindReplaceRequest {
    DocumentSnapshot snapshot;
    String pattern;       // as text/search.h takes it
    String replacement;   // any bytes
    SearchOptions options;
    // The bytes the added store of the document can still take (DOCUMENT_ADDED_SIZE_LIMIT less
    // its size), which is where the inserted text of every edit is copied to.
    uint64_t added_room;
};

// `match_count`, `joined_gap_size` and `text_size` are also set after TextTooLarge,
// NoRoomInDocument and ArenaFull, for the message: what the plan would have needed.
struct FindReplacePlan {
    uint64_t match_count;
    // G: gaps smaller than this were joined; 0 when no matches were joined.
    uint64_t joined_gap_size;
    // The inserted text of all edits together, as the histogram gives it; the edits insert at most
    // this much.
    uint64_t text_size;
    // In the arena, ascending and not touching in a way document_apply_edits refuses: each starts
    // at or behind the end of the one before it. Offsets refer to the snapshot.
    DocumentEdit *edits;
    uint32_t edit_count;
};

// Fills `plan` with the edits that replace every match of request->pattern in request->snapshot
// by request->replacement; the edits and their text are allocated in `arena`. After every result
// but Ok the arena is as it was found and the plan has no edits. The control counts both passes:
// its total size is twice the size of the snapshot.
FindReplaceResult find_replace_plan_create(FindReplacePlan *plan, const FindReplaceRequest *request, Arena *arena,
                                           JobControl *control);
