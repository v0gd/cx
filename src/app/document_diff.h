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
//            the lines it touched count as differing. O(log hunks) per change and the hunks that
//            have to move in the array, so the hunks are a correct description of the difference
//            in every frame.
//   refine   Hunks that changes touched are compared again line by line on the main loop thread,
//            as long as they are small. A hunk shrinks to what really differs, or disappears when
//            the user restored the base text. Bounded by a line limit per call.
//   compute  A job hashes every line of a snapshot and compares the whole file (diff_lines). Its
//            result replaces the hunks once the changes made since the snapshot were applied to
//            it. This is what finds the best alignment after large changes.
//
// All three count lines as diff/diff.h says: follow and refine keep the empty last line of either
// text out of the hunks, and a last line without a newline is hashed as differing from every line
// that has one.
//
// The application calls follow after every change of a document, before a Layout built on the
// hunks is used again: between a change and its follow a hunk can reach behind the last line of
// the document, which view/layout.h does not check. Once per frame is therefore not enough for a
// frame that applies several changes. It calls refine every frame for the documents it shows, and
// starts a compute job when needs_compute is set and no such job is running for the document.

// Files with more lines on either side are not compared: the hashes and the scratch memory of
// diff_lines would not be bounded otherwise. The application says so in the status line.
constexpr uint64_t DOCUMENT_DIFF_LINE_LIMIT = 1ull << 24;
// A difference of more hunks is shown with this many: the last one replaces every base line below
// the others with every document line below them (diff_lines), and the status line counts those
// lines as modified. document_diff_compute says so with TooManyHunks, and the application in the
// status line (app/project_git.h). Measured with every second of 4.5 million lines changed:
// 1,048,576 hunks, the last of 200,889 lines.
constexpr uint64_t DOCUMENT_DIFF_HUNK_LIMIT = 1ull << 20;
// A hunk is refined when it has at most this many lines and bytes on each side.
constexpr uint64_t DOCUMENT_DIFF_REFINE_LINE_LIMIT = 4096;
constexpr uint64_t DOCUMENT_DIFF_REFINE_SIZE_LIMIT = 1ull << 20;
constexpr uint64_t DOCUMENT_DIFF_REFINE_WORK_LIMIT = 1ull << 18;
// What costs a document_diff_refine call as much as one line of a hunk: bytes of the document lines
// it hashes, and pairs of a base line and a document line of a hunk it has diff_lines compare.
constexpr uint64_t DOCUMENT_DIFF_REFINE_SIZE_PER_LINE = 256;
constexpr uint64_t DOCUMENT_DIFF_REFINE_WORK_PER_LINE = 64;
constexpr uint32_t DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT = 8;
// Hunks that one document_diff_follow or document_diff_set_hunks call moves within the hunks array
// while it applies changes, about 10 ms. Changes that ascend or descend through the document, as
// those of one document_apply_edits, undo or redo call do, move every hunk at most twice however
// many they are; only changes that keep jumping between distant places of a document with many
// hunks get here.
constexpr uint64_t DOCUMENT_DIFF_FOLLOW_WORK_LIMIT = 1ull << 23;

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
    Array<uint64_t> hashes;    // one line hash per line of `document` that a diff counts
};

enum struct DiffBaseResult : uint8_t {
    Ok,
    TooManyLines,   // more than DOCUMENT_DIFF_LINE_LIMIT
    Cancelled,
};

// `text` is the decoded content of the file at the base (file_text_decode) and stays valid and
// unchanged until diff_base_destroy. O(text.size). After anything but Ok `base` is zero-filled.
// The text is read twice, so the total_size of `control` is set to twice its size.
DiffBaseResult diff_base_create(DiffBase *base, String text, JobControl *control);
void diff_base_destroy(DiffBase *base);

// The lines of `document` that a diff counts (diff/diff.h): all but an empty last line.
// O(log pieces).
uint64_t document_diffed_line_count(const Document *document);

struct DocumentLineRange {
    uint64_t first_line;
    uint64_t line_count;
};

struct DocumentDiff {
    // Ascending, never touching, and once follow has caught up with the document every hunk inside
    // both documents: what view/layout.h expects.
    Array<DiffHunk> hunks;
    DiffBaseKind base_kind;
    uint64_t base_line_count;   // the lines of the base that a diff counts; 0 unless the kind is Present
    // False while there is nothing to show: the base kind is None, or it is Present and the hunks
    // are awaited from a compute job (the first ones, or new ones after they were lost to a change
    // log that did not reach back, to a full hunks array or to DOCUMENT_DIFF_FOLLOW_WORK_LIMIT),
    // or it is Absent and its one hunk found no room.
    bool has_hunks;
    // The document changes up to here are reflected in `hunks`.
    uint64_t followed_change_sequence;
    // Document lines whose hunks follow has widened and refine has not looked at yet. Ascending,
    // not touching; when a range would be one too many, the two nearest are joined. A touched empty
    // last line, which no hunk holds, is kept as the line in front of it, where the last hunk ends.
    DocumentLineRange touched_ranges[DOCUMENT_DIFF_TOUCHED_RANGE_LIMIT];
    uint32_t touched_range_count;
    // The hunks are missing, or may be coarser or aligned worse than a compute result would be:
    // set by every change that follow applies while the base is Present, by set_hunks when it
    // applies changes or refuses, and by refine for a hunk it leaves coarser than it could be. The
    // application clears it when it starts the job, and decides how long after the last change
    // that is.
    bool needs_compute;
    // Incremented whenever `hunks` changes in any way, and whenever follow applies changes, which
    // alter the lines inside a hunk also where the hunk stays as it is, so that what is derived from
    // the hunks (pairs and intraline ranges on screen) knows when to start over.
    uint64_t hunks_generation;

    // Scratch, empty between calls: document_diff_set_hunks applies changes to the new hunks here
    // before they take the place of `hunks`; document_diff_refine keeps the hashes of the document
    // lines of one hunk and the hunks found inside it here.
    Array<DiffHunk> staged_hunks;
    Array<uint64_t> refine_hashes;
    Array<DiffHunk> refine_hunks;
};

// Reserves address space for two arrays of DOCUMENT_DIFF_HUNK_LIMIT hunks, 64 MB, and 160 KB for
// refine. Physical memory is committed as hunks are stored, up to twice their size where a call
// has moved them aside (follow with several changes, refine with several hunks that vanish or
// split). It is returned whenever the hunks are dropped or replaced: by document_diff_set_base, by
// a follow that drops them and by document_diff_set_hunks. Hunks that a change joins or refine
// removes keep their memory until then.
void document_diff_create(DocumentDiff *diff);
// For tests: `hunks` has room for `hunk_capacity` hunks, at least one, instead of DOCUMENT_DIFF_HUNK_LIMIT.
void document_diff_create_with_hunk_capacity(DocumentDiff *diff, uint64_t hunk_capacity);
void document_diff_destroy(DocumentDiff *diff);

// Starts over for a base that was just loaded or chosen. Present: `base_line_count` is the number
// of lines of the base that a diff counts (DiffBase.hashes.count); no hunks until the first compute
// result, needs_compute set. Absent: one hunk that adds every line of the document, none for a
// document without a line, kept so by follow; nothing is ever refined or computed. The hunk has
// room in `hunks`, which is empty then; should it find none all the same, has_hunks stays false and
// every follow, also one without a change, tries again. None: no hunks. `base_line_count` is read
// for Present only.
void document_diff_set_base(DocumentDiff *diff, const Document *document, DiffBaseKind base_kind, uint64_t base_line_count);

// Applies the document changes since followed_change_sequence. O(changes * log hunks) plus the
// hunks that move in the array: in a call with one change that adds or removes lines or adds a
// hunk, those behind it; in a call with several changes, those between the places of one change
// and the next, at most DOCUMENT_DIFF_FOLLOW_WORK_LIMIT in all, and those behind the place of the
// last. When the changes are no longer in the change log, `hunks` is full or that limit is
// exceeded, the hunks are dropped (has_hunks false, needs_compute set).
void document_diff_follow(DocumentDiff *diff, const Document *document);

// Compares the hunks that overlap the touched ranges again, from the first to the last: hashes
// their document lines (document_hash_line), runs diff_lines against the base hashes of the hunk
// with DOCUMENT_DIFF_REFINE_WORK_LIMIT, and replaces the hunk by the result. A hunk with lines on
// one side only has nothing to compare and stays. A hunk beyond the refine limits is left as it is
// and needs_compute is set, as it is when diff_lines returns false (its hunks are then not those
// of a call without a work limit; they replace the hunk all the same) or the result does not fit
// into `hunks`. Returns true when touched ranges are left for the next call.
//
// `line_limit` bounds the work of a call: it stops once the hunks it has looked at cost that much;
// with a `line_limit` of 0 it looks at none, changes nothing and returns true while touched ranges
// are left. A hunk costs its lines on both sides, and a hunk that is compared one line more per
// DOCUMENT_DIFF_REFINE_SIZE_PER_LINE bytes of its document lines and per
// DOCUMENT_DIFF_REFINE_WORK_PER_LINE pairs of one of its base lines and one of its document lines,
// of which no more than DOCUMENT_DIFF_REFINE_WORK_LIMIT count: an estimate of the work diff_lines
// does, which that limit bounds. A hunk at the refine limits costs 16,384 lines and takes up to
// about 2.5 ms; a line of cost takes 0.1 to 0.4 us, the most where every hunk is one line against
// one line; a hunk that is not compared costs its lines and takes O(log hunks). A call therefore
// takes at most what `line_limit` lines and one hunk at the refine limits take, plus O(hunks) when
// hunks vanish or split: the hunks behind the first of them move once, and at most twice more when
// others follow in the same call. The cost does not count the pieces of the document lines: where
// edits have cut them into a piece per byte, hashing takes up to five times as long, about 10 ms
// for a hunk at the refine limits.
//
// Does nothing, and returns whether touched ranges are left, while follow has not caught up with
// the document. `base` is the base the hunks were computed against. `scratch` needs
// DIFF_SCRATCH_SIZE_PER_LINE bytes per line of the largest hunk refined and is rewound before
// returning; with less, that hunk is left to compute.
bool document_diff_refine(DocumentDiff *diff, const Document *document, const DiffBase *base, uint64_t line_limit,
                          Arena *scratch);

enum struct DocumentDiffResult : uint8_t {
    Ok,
    Coarse,         // diff_lines returned false without being cancelled: correct hunks, coarser than they could be
    TooManyLines,   // the snapshot has more than DOCUMENT_DIFF_LINE_LIMIT lines; no hunks
    Cancelled,
    TooManyHunks,   // Coarse with `hunks` full: the last hunk holds every line below the others
};

// Runs in a job: hashes the lines of `snapshot` and appends the hunks against `base` to `hunks`,
// which has room for at least one hunk and holds what it held before after TooManyLines and
// Cancelled. Reserves and releases its own working memory: 8 bytes per document line and
// DIFF_SCRATCH_SIZE_PER_LINE bytes per line of either side. O(snapshot size) plus diff_lines.
// The total_size of `control` is set to the size of the snapshot.
DocumentDiffResult document_diff_compute(const DocumentSnapshot *snapshot, const DiffBase *base, uint64_t work_limit,
                                         Array<DiffHunk> *hunks, JobControl *control);

// Installs a compute result made from a snapshot at `change_sequence`: copies the hunks and
// applies the changes the document has seen since, whose lines are then the only touched ranges.
// O(hunk_count) for the copy, 32 MB and about 2 ms at DOCUMENT_DIFF_HUNK_LIMIT, plus what follow
// costs for those changes. Returns false, leaving `diff` as it was with needs_compute set, when
// those changes are no longer in the change log, the hunks do not fit,
// DOCUMENT_DIFF_FOLLOW_WORK_LIMIT is exceeded or the hunks reach beyond the last line of the
// document. Returns false and changes nothing unless the base kind is Present.
bool document_diff_set_hunks(DocumentDiff *diff, const Document *document, const DiffHunk *hunks, uint64_t hunk_count,
                             uint64_t change_sequence);
// The same without the copy, for a compute result in an array of the capacity of the diff's own
// (document_diff_create: DOCUMENT_DIFF_HUNK_LIMIT): the array changes places with one of the diff's,
// O(1), where the copy into memory that was returned to the OS takes 3 to 5 ms at 800,000 hunks.
// An array of another capacity is copied. `hunks` is empty afterwards, whatever is returned.
bool document_diff_take_hunks(DocumentDiff *diff, const Document *document, Array<DiffHunk> *hunks,
                              uint64_t change_sequence);
