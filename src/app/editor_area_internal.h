#pragma once

#include "app/editor_area.h"

// What the parts of the editor area share; nothing here is for other modules.

// Bytes [start_offset, end_offset) of `document`, which lie inside it: in the document when they are
// contiguous in memory, otherwise copied to `scratch`. False, with `text` empty, when `scratch` is
// full. Valid until the next change of the document. O(log pieces + size).
bool document_range_text(const Document *document, uint64_t start_offset, uint64_t end_offset, Arena *scratch, String *text);

// Forgets everything when `hunks_generation` is not the one the details were computed for.
void hunk_details_follow(HunkDetails *details, uint64_t hunks_generation);

// The detail of `hunk`, or null when it has not been computed. O(log details).
const HunkDetail *hunk_details_find(const HunkDetails *details, const DiffHunk *hunk);

// What a frame has spent on hunk details so far.
struct HunkDetailsFrame {
    uint64_t start_nanoseconds;
    uint64_t budget_nanoseconds;
    bool has_worked;    // the first pairing or comparison of the frame is made whatever the budget
    bool has_dropped;   // everything was dropped once in this frame to make room
};

enum struct HunkDetailsResult : uint8_t {
    // The hunk has all the details this frame can give it: all there are, or those that `scratch`
    // and the arena of the details had room for.
    Complete,
    Outstanding,   // the budget of the frame is used up: more in a later frame
};

// Pairs the lines of `hunk` (a hunk of `layout`, which has a base document) and compares its pairs,
// as far as the budget of `frame` allows. A hunk with lines on one side only, or with more than
// DIFF_PAIRING_LINE_LIMIT lines on a side, has no details and is Complete. `scratch` is left as it
// was found.
HunkDetailsResult hunk_details_compute(HunkDetails *details, const Layout *layout, const DiffHunk *hunk, Arena *scratch,
                                       HunkDetailsFrame *frame);
