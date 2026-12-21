#pragma once

#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"
#include "diff/diff.h"
#include "text/document.h"

// The hunks between one document and the same file at the base, kept current while the document
// changes. Three mechanisms work together, each slower and more exact than the one before:
//
//   follow   Every document change is applied to the hunks right away (diff_hunks_apply_change):
//            the lines it touched count as differing. O(log hunks) per change, so the hunks are
//            a correct description of the difference in every frame.
//   refine   Hunks that changes touched are compared again line by line on the main loop thread,
//            as long as they are small. A hunk shrinks to what really differs, or disappears when
//            the user restored the base text. Bounded by a line limit per call.
//   compute  A job hashes every line of a snapshot and compares the whole file (diff_lines). Its
//            result replaces the hunks once the changes made since the snapshot were applied to
//            it. This is what finds the best alignment after large changes.
//
// The application calls follow and refine every frame for the documents it shows and starts a
// compute job when needs_compute is set and no such job is running for the document.

// Files with more lines on either side are not compared: the hashes and the scratch memory of
// diff_lines would not be bounded otherwise. The application says so in the status line.
constexpr uint64_t DOCUMENT_DIFF_LINE_LIMIT = 1ull << 24;
constexpr uint64_t DOCUMENT_DIFF_HUNK_LIMIT = 1ull << 20;
// A hunk is refined when it has at most this many lines and bytes on each side.
constexpr uint64_t DOCUMENT_DIFF_REFINE_LINE_LIMIT = 4096;
constexpr uint64_t DOCUMENT_DIFF_REFINE_SIZE_LIMIT = 1ull << 20;
constexpr uint64_t DOCUMENT_DIFF_REFINE_WORK_LIMIT = 1ull << 18;
constexpr uint32_t DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT = 8;

enum struct DiffBaseKind : uint8_t {
    None,      // nothing to compare with: no repository, no base, or the file at the base could not be used
    Absent,    // the file does not exist at the base: every line of the document is added
    Present,
};

// The file as it is at the base: created in a job, immutable afterwards, read by the main loop
// thread and by compute jobs at the same time. The application destroys it when the document and
// every job that was given it are done with it.
struct DiffBase {
    Document document;         // never edited
    Array<uint64_t> hashes;    // one line hash per line of `document`
};

enum struct DiffBaseResult : uint8_t {
    Ok,
    TooManyLines,   // more than DOCUMENT_DIFF_LINE_LIMIT
    Cancelled,
};

// `text` is the decoded content of the file at the base (file_text_decode) and stays valid and
// unchanged until diff_base_destroy. O(text.size). After anything but Ok `base` is zero-filled.
DiffBaseResult diff_base_create(DiffBase *base, String text, JobControl *control);
void diff_base_destroy(DiffBase *base);

struct DocumentLineRange {
    uint64_t first_line;
    uint64_t line_count;
};

struct DocumentDiff {
    // Ascending, never touching, every hunk inside both documents: what view/layout.h expects.
    Array<DiffHunk> hunks;
    DiffBaseKind base_kind;
    // False while there is nothing to show: the base kind is None, or it is Present and the hunks
    // are awaited from a compute job (the first ones, or new ones after they were lost to a change
    // log that did not reach back or to a full hunks array).
    bool has_hunks;
    // The document changes up to here are reflected in `hunks`.
    uint64_t followed_change_sequence;
    // Document lines whose hunks follow has widened and refine has not looked at yet. Ascending,
    // not touching; when a range would be one too many, the two nearest are joined.
    DocumentLineRange touched_ranges[DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT];
    uint32_t touched_range_count;
    // The hunks are missing, or may be coarser or aligned worse than a compute result would be:
    // set by every change that follow applies while the base is Present. The application clears it
    // when it starts the job, and decides how long after the last change that is.
    bool needs_compute;
    // Incremented whenever `hunks` changes in any way, so that what is derived from the hunks
    // (pairs and intraline ranges on screen) knows when to start over.
    uint64_t hunks_generation;
};

void document_diff_create(DocumentDiff *diff);
void document_diff_destroy(DocumentDiff *diff);

// Starts over for a base that was just loaded or chosen. Present: no hunks until the first
// compute result, needs_compute set. Absent: one hunk that adds every line of the document, kept
// so by follow; nothing is ever refined or computed. None: no hunks.
void document_diff_set_base(DocumentDiff *diff, const Document *document, DiffBaseKind base_kind);

// Applies the document changes since followed_change_sequence. O(changes * log hunks), plus
// O(hunks) for each change that adds or removes lines. When the changes are no longer in the
// change log, or `hunks` is full, the hunks are dropped (has_hunks false, needs_compute set).
void document_diff_follow(DocumentDiff *diff, const Document *document);

// Compares the hunks that overlap the touched ranges again: hashes their document lines
// (document_hash_line), runs diff_lines against the base hashes of the hunk with
// DOCUMENT_DIFF_REFINE_WORK_LIMIT, and replaces the hunk by the result. A hunk beyond the refine
// limits is left as it is and needs_compute is set. Stops after `line_limit` document lines and
// returns true when touched ranges are left for the next call. Requires that follow has caught up
// with the document. `scratch` needs DIFF_SCRATCH_SIZE_PER_LINE bytes per line of the largest
// hunk refined and is rewound before returning; with less, that hunk is left to compute.
bool document_diff_refine(DocumentDiff *diff, const Document *document, const DiffBase *base, uint64_t line_limit,
                          Arena *scratch);

enum struct DocumentDiffResult : uint8_t {
    Ok,
    Coarse,         // the work limit ran out or `hunks` was full: correct hunks, coarser than they could be
    TooManyLines,   // the snapshot has more than DOCUMENT_DIFF_LINE_LIMIT lines; no hunks
    Cancelled,
};

// Runs in a job: hashes the lines of `snapshot` and appends the hunks against `base` to `hunks`.
// Reserves and releases its own working memory: 8 bytes per document line and
// DIFF_SCRATCH_SIZE_PER_LINE bytes per line of either side. O(snapshot size) plus diff_lines.
DocumentDiffResult document_diff_compute(const DocumentSnapshot *snapshot, const DiffBase *base, uint64_t work_limit,
                                         Array<DiffHunk> *hunks, JobControl *control);

// Installs a compute result made from a snapshot at `change_sequence`: copies the hunks and
// applies the changes the document has seen since, whose lines are then the only touched ranges.
// Returns false, leaving `diff` as it was with needs_compute set, when those changes are no longer
// in the change log or the hunks do not fit.
bool document_diff_set_hunks(DocumentDiff *diff, const Document *document, const DiffHunk *hunks, uint64_t hunk_count,
                             uint64_t change_sequence);
