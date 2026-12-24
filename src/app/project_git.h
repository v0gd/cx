#pragma once

#include "app/command.h"
#include "app/document_diff.h"
#include "app/job_kind.h"
#include "app/ui.h"
#include "base/base.h"
#include "base/memory.h"
#include "base/string.h"
#include "git/git_changed_files.h"
#include "git/git_objects.h"
#include "git/git_repository.h"
#include "platform/platform.h"
#include "render/draw.h"

struct App;
enum struct Focus : uint8_t;
struct Job;

// The repository of a project: what makes the live diff. For every project whose directory lies in
// a work tree the part opens the repository, resolves the base (a commit), lists the files of the
// base, gives every tab the file as it is at the base (a DiffBase) and keeps the hunks of the tab
// current through compute jobs. It reads the git directory only (src/git) and notices what git
// commands change there by reading HEAD and the base ref again: after a directory change, when the
// window gets the focus and on a timer.
//
// State: ProjectGit, one per project (Project.git), ProjectGitTab, one per tab (Tab.git), and
// ProjectGitTables, one per application (App.git_tables), which holds what jobs read and what
// therefore outlives a project or a tab that is closed while its jobs run. Only this part writes
// them. Of the core's state it writes Tab.diff (through document_diff_set_base,
// document_diff_follow and document_diff_take_hunks, and needs_compute, which it clears when it
// starts a compute job), AppDocument.job_count (through app_document_begin_job and
// app_document_end_job, for the snapshots its compute jobs read), the selection and the scroll
// position of Tab.view (the hunk commands, and ghost rows above the first line, below), App.focus
// (Focus::BasePicker while the base picker is open, whoever had it before when the picker closes,
// Focus::EditorArea when a changed file was opened) and nothing else. It opens tabs through tab_open and
// app_document_open_removed and speaks through the status line.
//
// Jobs. A GitRepository is used by one thread at a time, so every job that reads one runs in the
// lane of that value: an entry of the repository table has two values and two lanes, one for long
// calls (resolving the base with its files, listing the changed files) and one for short ones
// (reading HEAD and the base ref again, reading one blob, listing the refs), so that neither a tab
// nor the base picker waits for a listing of files. Compute jobs read no repository and run in no
// lane.
//
// What is lent to jobs is counted: a repository entry, a base and a diff base each count the jobs
// that were given them and are closed or destroyed only when their owner has let go of them and
// the last of those jobs was taken. A job result is used only when it is still wanted: its project
// and its tab exist, and the base and the diff base it was made for are the ones in use.
//
// The changed files of a project (git/git_changed_files.h) are listed by a job on the long lane
// against the base in use, for the project's directory and what lies below it. A list is shown
// only when it is current (the rule at the end of git_changed_files.h); it is then a
// ProjectGitChangedList of its own, immutable, so that the side panel and the jobs of other parts
// read it while the next run is under way. See "The changed files" below.
//
// What the user sees and does besides: the items of the status line (project_git_add_status_items),
// the base picker (project_git_open_base_picker) and the hunk commands (project_git_handle_command).

// A project and as many that are closing while their jobs run: twice APP_PROJECT_LIMIT.
constexpr uint32_t PROJECT_GIT_REPOSITORY_LIMIT = 32;
// The lanes of the repository entry r are PROJECT_GIT_LANE_FIRST + 2 * r for the long calls and
// that plus one for the short ones.
constexpr uint32_t PROJECT_GIT_LANE_FIRST = 0;   // JOB_LANE_PROJECT_FIRST of app/job.h
// The bases in use and those that jobs of an earlier base still read. When all are taken, a
// project waits for its base until a job is taken.
constexpr uint32_t PROJECT_GIT_BASE_LIMIT = 64;
// The paths and object ids of the files of one base; a tree with more is reported and the project
// shows no diff. A file takes 56 bytes and its path: 100,000 files take about 10 MB.
constexpr uint64_t PROJECT_GIT_BASE_ARENA_SIZE = 1ull << 30;
constexpr uint32_t PROJECT_GIT_REF_NAME_SIZE_LIMIT = 1024;
// The text that says why a repository cannot be read; a longer one is cut.
constexpr uint32_t PROJECT_GIT_OPEN_PROBLEM_SIZE_LIMIT = 160;
constexpr uint32_t PROJECT_GIT_BRANCH_NAME_SIZE_LIMIT = 256;
// Code points and bytes of a branch or ref name in an item of the status line; a longer name ends
// in "…". The bytes leave room in STATUS_ITEM_SIZE_LIMIT for what stands around the name.
constexpr uint32_t PROJECT_GIT_STATUS_NAME_CODE_POINT_LIMIT = 24;
constexpr uint32_t PROJECT_GIT_STATUS_NAME_SIZE_LIMIT = 40;
// Hunks of the active tab that one frame counts for the status line: 0.1 ms. The hunks of a
// document at DOCUMENT_DIFF_HUNK_LIMIT are counted over 16 frames, during which the item shows
// the counts it had.
constexpr uint64_t PROJECT_GIT_COUNTED_HUNK_LIMIT = 1ull << 16;
// A tab has at most two diff bases, the one its hunks are against and a newer one that waits for
// its first hunks; the rest is for those that jobs fill, still read or destroy: 2 * APP_TAB_LIMIT + JOB_LIMIT.
// When all are taken, a tab waits for its base until a job is taken.
constexpr uint32_t PROJECT_GIT_DIFF_BASE_LIMIT = 2304;
// A file whose version at the base is larger is not compared: the version is held in memory whole.
// What the base of a tab takes: its decoded text, 8 bytes per line for the line hashes, and the
// Document over the text, about 55 KB and 1/512 of the text.
constexpr uint64_t PROJECT_GIT_BASE_SIZE_LIMIT = 256ull << 20;
// A diff base that nobody uses any more and whose text and line hashes together are larger is
// destroyed by a DiffBaseRelease job: returning PROJECT_GIT_BASE_SIZE_LIMIT to the system took
// 2.1 to 2.3 ms of the frame that closed the tab. Below this size it takes at most 0.2 ms, and
// that is what a larger one costs the frame too while no job is free or the application closes.
constexpr uint64_t PROJECT_GIT_INLINE_RELEASE_SIZE_LIMIT = 16ull << 20;
// What diff_lines may spend on a compute job beyond its linear passes (diff/diff.h); a result that
// needed more is coarser than it could be and is shown all the same.
constexpr uint64_t PROJECT_GIT_COMPUTE_WORK_LIMIT = 1ull << 28;
// A compute job starts when the document has not changed for this long, or when that long has
// passed since the last one started.
constexpr uint64_t PROJECT_GIT_COMPUTE_QUIET_NANOSECONDS = 150000000;
constexpr uint64_t PROJECT_GIT_COMPUTE_INTERVAL_NANOSECONDS = 1000000000;
// How often HEAD and the base ref of every project are read again whatever the watches report,
// while the window has the focus. Not in a headless run, whose time is a counter (app/app.h).
constexpr uint64_t PROJECT_GIT_CHECK_INTERVAL_NANOSECONDS = 3000000000;
// The git directory and the common directory.
constexpr uint32_t PROJECT_GIT_WATCH_LIMIT = 2;
// The commits git_merge_base may visit, about 250 MB of the repository's scratch; a merge base
// that is farther away is reported and the project shows no diff.
constexpr uint32_t PROJECT_GIT_MERGE_BASE_COMMIT_LIMIT = 1u << 20;

// The lists that are shown, those a run fills and those that jobs of other parts still read. When
// all are taken, a run waits until one is given back.
constexpr uint32_t PROJECT_GIT_CHANGED_LIST_LIMIT = 64;
// What a run of the changed files may read to tell whether a file whose stat() values differ from
// its index entry really differs: no file larger than the first, and no more than the second in
// all. What is beyond is listed as modified and GitChangedFile.is_unverified. A file is read once:
// its object id is kept while its stat() values stay the same (GitChangedFiles.hashed_files).
constexpr uint64_t PROJECT_GIT_HASHED_FILE_SIZE_LIMIT = 256ull << 20;
constexpr uint64_t PROJECT_GIT_HASHED_SIZE_LIMIT = 1ull << 30;
// The changed files are listed again when no directory of the work tree has changed for the first
// time, or when the oldest change has waited for the second.
constexpr uint64_t PROJECT_GIT_LIST_QUIET_NANOSECONDS = 300000000;
constexpr uint64_t PROJECT_GIT_LIST_WAIT_NANOSECONDS_LIMIT = 2000000000;
// A run whose list is not current (git was at work on the index) is repeated after the first, at
// most as often as the second; then the status line says so and the list waits for the next change.
constexpr uint64_t PROJECT_GIT_LIST_RETRY_NANOSECONDS = 500000000;
constexpr uint32_t PROJECT_GIT_LIST_RETRY_LIMIT = 8;

enum struct ProjectGitJobKind : uint8_t {
    RepositoryOpen = JOB_KIND_PROJECT_GIT_FIRST,
    BaseResolve,
    BaseCheck,
    TabBaseLoad,
    DiffCompute,
    ChangedFilesList,
    RefsList,
    DiffBaseRelease,
};

// Which GitRepository of an entry a job uses.
enum struct ProjectGitCalls : uint8_t {
    Long,
    Short,
    Count,
};

// The two GitRepository values of one project. An entry is taken when its open job starts and is
// freed when the project has let go of it (is_closing) and job_count is 0.
struct ProjectGitRepository {
    bool is_used;
    bool is_closing;
    uint32_t job_count;   // jobs that were given this entry and were not taken yet
    GitRepository values[(uint32_t)ProjectGitCalls::Count];
    // What the runs of the changed files keep from one to the next (the object ids of the files
    // they read) and the list of the latest run. Only jobs of the long lane touch it.
    GitChangedFiles changed_files;
};

// The files of one base commit. Written by the resolve job the entry was taken for, immutable from
// then on, and destroyed when its project has let go of it (is_released) and job_count is 0.
struct ProjectGitBase {
    bool is_used;
    bool is_released;
    uint32_t job_count;
    Arena arena;          // `files` and their paths
    GitObjectId tree_id;
    GitTreeFile *files;   // ascending by path; none for a base without a commit
    uint32_t file_count;
};

// One file as it is at a base. Written by the load job the entry was taken for, immutable from
// then on, and destroyed when its tab has let go of it (is_released) and job_count is 0; one
// beyond PROJECT_GIT_INLINE_RELEASE_SIZE_LIMIT by a DiffBaseRelease job, which holds the entry
// until it is taken.
struct ProjectGitDiffBase {
    bool is_used;
    bool is_released;
    uint32_t job_count;
    Arena arena;          // the decoded text that `base` was created from
    DiffBase base;
    GitObjectId blob_id;
};

// The changed files of a project as they are shown: a copy of the list of a run that was current.
// Written by the list job the entry was taken for, immutable from then on, and destroyed when its
// project has let go of it (is_released) and job_count is 0.
struct ProjectGitChangedList {
    bool is_used;
    bool is_released;
    uint32_t job_count;
    Arena arena;                  // `items`, their paths and `directory_path`
    // Different for every list that was ever shown in this process; never 0.
    uint64_t generation;
    GitChangedFile *items;        // ascending by path as unsigned bytes; paths relative to the work tree
    uint32_t count;
    bool is_truncated;            // GitChangedFiles.is_truncated of the run
    uint32_t unverified_count;    // items that are is_unverified
    uint32_t directory_count;     // items that are is_directory
    // The directory of the project relative to the work tree, in git's spelling; empty when the
    // project is the work tree. Every item lies at or below it.
    String directory_path;
    // For a repository that is_case_insensitive: the items once more, their paths with ASCII
    // letters in lower case and ascending by those; null otherwise. project_git_path_state finds
    // in them a path that the disk spells in another case than git does.
    GitChangedFile *folded_items;
};

enum struct ProjectGitBaseKind : uint8_t {
    Head,        // the commit HEAD names: what `git diff HEAD` compares with
    RefTip,      // the commit a branch or tag names
    MergeBase,   // the commit where that ref and HEAD parted: what a pull request compares with
};

// What the user compares a project with.
struct ProjectGitBaseChoice {
    ProjectGitBaseKind kind;
    // For RefTip and MergeBase: as GitRef.kind and GitRef.name.
    GitRefKind ref_kind;
    uint8_t ref_name[PROJECT_GIT_REF_NAME_SIZE_LIMIT];
    uint32_t ref_name_size;
};

// The base picker: the popup in which the user chooses what a project is compared with.
//
// It lists "HEAD" and every ref git_refs_list gives, which a job reads when the popup opens. The
// refs a project is compared with most stand first: the local branches "main" and "master" and
// the remote branches of those names ("origin/main", the name of the remote without a "/"), as
// the list has them and at most PROJECT_GIT_PICKER_LEADING_REF_LIMIT of them; the job moves them
// to the front of `refs`. Behind them stands HEAD, and behind it every other ref as the list has
// it: local branches, remote branches, tags. The rows are numbered in that order: row r is
// refs[r] in front of leading_ref_count, HEAD at it, and refs[r - 1] behind it. `matches` holds
// the rows whose name contains the text of the field, ASCII letters compared without case; every
// row when the field is empty.
constexpr uint32_t PROJECT_GIT_PICKER_ROW_LIMIT = GIT_REF_LIMIT + 1;
constexpr uint32_t PROJECT_GIT_PICKER_LEADING_REF_LIMIT = 16;
// Address space for the refs and their names: the list is cut (ArenaFull) when 100000 names
// average more than 2.5 KB, which no file system lets them.
constexpr uint64_t PROJECT_GIT_PICKER_ARENA_SIZE = 256ull << 20;
constexpr uint32_t PROJECT_GIT_PICKER_CELL_COUNT = 64;
constexpr uint32_t PROJECT_GIT_PICKER_LIST_ROW_COUNT = 12;
// Bytes of names one frame compares with the text of the field, and 16 for every row it looks at:
// 0.3 ms. The rows found so far are shown, and the list grows in the frames that follow. One name
// is compared in one piece, at most its size times the size of the text.
constexpr uint64_t PROJECT_GIT_PICKER_FILTER_WORK_LIMIT = 1ull << 18;

struct ProjectGitBasePicker {
    bool is_open;
    Focus focus_before;           // who gets the keys back when the popup closes
    uint32_t project_index;
    UiTextField field;
    // What choosing a ref gives: MergeBase or RefTip.
    ProjectGitBaseKind ref_base_kind;

    // The refs, in `arena`, which the RefsList job fills: nobody else touches the arena or reads
    // `refs` while is_listing.
    Arena arena;
    const GitRef *refs;
    uint32_t ref_count;
    uint32_t leading_ref_count;   // the refs that stand in front of HEAD
    bool is_listing;              // the job list_job_index runs
    uint32_t list_job_index;
    bool is_list_wanted;          // a job is to be started, when the one that runs was taken
    bool is_destroy_wanted;       // the project of the popup was closed while the job ran
    GitResult list_result;        // of the job whose refs are shown; LimitExceeded for a list that was cut

    // The filter. Rows in front of filter_next_row were looked at with `pattern`, the text of the
    // field at filtered_text_generation in lower case.
    Array<uint32_t> matches;
    uint8_t pattern[UI_TEXT_FIELD_SIZE_LIMIT];
    uint32_t pattern_size;
    uint64_t filtered_text_generation;
    uint32_t filter_next_row;
    // The first filter after the refs arrived selects the row of the choice in effect.
    bool should_select_choice;
    uint32_t selected_match_index;   // in `matches`
    double scroll_y;
    bool should_show_selection;      // the list scrolls the selected row into view when it is drawn next
};

struct ProjectGitTables {
    ProjectGitRepository repositories[PROJECT_GIT_REPOSITORY_LIMIT];
    ProjectGitBase bases[PROJECT_GIT_BASE_LIMIT];
    ProjectGitDiffBase diff_bases[PROJECT_GIT_DIFF_BASE_LIMIT];
    ProjectGitBasePicker base_picker;
    ProjectGitChangedList changed_lists[PROJECT_GIT_CHANGED_LIST_LIMIT];
    uint64_t last_changed_list_generation;
    uint32_t last_tab_id;
    bool was_window_focused;           // WindowState.is_focused as the last update saw it
    uint64_t next_check_nanoseconds;   // when the timer asks every project for a check next
};

// What HEAD names, for the status line.
struct ProjectGitHead {
    bool is_known;
    bool is_detached;
    GitObjectId commit_id;       // zero for a branch without a commit
    // Empty when is_detached. A longer name is cut where a code point ends.
    uint8_t branch_name[PROJECT_GIT_BRANCH_NAME_SIZE_LIMIT];
    uint32_t branch_name_size;
};

// Lines of a document as its hunks tell them (diff/diff.h): a hunk with b base lines and d document
// lines has min(b, d) modified lines, and its other lines are added (d > b) or removed (b > d).
struct ProjectGitLineCounts {
    uint64_t added_count;
    uint64_t modified_count;
    uint64_t removed_count;
};

// Why a project or a tab shows no diff. The words for each are in project_git_append_problem.
enum struct ProjectGitProblem : uint8_t {
    None,
    // Of a project.
    RefGone,            // the base ref does not exist (any more)
    NoCommonCommit,     // MergeBase: the ref and HEAD share no commit, or HEAD has no commit
    MergeBaseTooFar,    // beyond PROJECT_GIT_MERGE_BASE_COMMIT_LIMIT
    TooManyFiles,       // the files of the base do not fit into PROJECT_GIT_BASE_ARENA_SIZE or GIT_TREE_FILE_LIMIT
    // Of a project or a tab.
    ObjectMissing,      // the repository does not hold an object of the base: a partial or shallow clone, or damage
    Unreadable,         // any other GitResult, which is kept beside the problem
    // Of a tab.
    OutsideWorkTree,    // the file lies in no work tree, or at or below a git directory
    OtherRepository,    // the file lies in the work tree of another repository: a submodule, a nested clone
    SymbolicLink,       // the file is a symbolic link at the base
    Submodule,          // the file is a submodule at the base
    StoredInLfs,        // the base holds the stand-in of Git LFS
    TooLarge,           // the version at the base is beyond PROJECT_GIT_BASE_SIZE_LIMIT
    TooManyLines,       // either side is beyond DOCUMENT_DIFF_LINE_LIMIT
};

// The step of a resolve job that failed.
enum struct ProjectGitStep : uint8_t {
    None,
    Head,
    Ref,
    MergeBase,
    Commit,
    Files,
};

// What a job of this part reads and writes, beside Job.arena. A job reads nothing else.
struct ProjectGitJobParameters {
    uint32_t repository_index;
    ProjectGitRepository *repository;   // the entry `repository_index`
    String path;                        // in the job's arena
    // BaseResolve.
    ProjectGitBaseKind base_kind;
    GitRefKind ref_kind;
    String ref_name;                    // in the job's arena
    uint32_t base_index;
    ProjectGitBase *base;               // the entry `base_index`, which the job fills
    bool has_known_tree;                // the files of `known_tree_id` are in use: they are not listed again
    GitObjectId known_tree_id;
    // TabBaseLoad: `path` is the file of the tab's document and `base` is read, not written.
    uint32_t tab_id;
    uint64_t base_generation;
    uint32_t diff_base_index;
    ProjectGitDiffBase *diff_base;      // the entry `diff_base_index`, which the job fills (DiffBaseRelease: destroys)
    bool has_known_blob;                // the tab has the diff base of `known_blob_id`: it is not read again
    GitObjectId known_blob_id;
    // DiffCompute: `diff_base` is read, not written, and so is the document through `snapshot`,
    // whose pieces are in the job's arena. `document_generation` is AppDocument.generation of the
    // document the snapshot was taken of.
    DocumentSnapshot snapshot;
    uint32_t document_generation;
    // ChangedFilesList: `path` is the directory of the project, `base` is read, `changed_list` is
    // filled, and `previous_list`, the list that is shown, is read; null when none is shown.
    uint32_t changed_list_index;
    ProjectGitChangedList *changed_list;
    uint32_t previous_list_index;
    const ProjectGitChangedList *previous_list;
    uint64_t hashed_file_size_limit;
    uint64_t hashed_size_limit;
    // DiffCompute: ProjectGit.diff_hunk_limit.
    uint64_t diff_hunk_limit;
    // RefsList: the arena of the base picker, which the job empties and fills.
    Arena *refs_arena;
};

struct ProjectGitJobResult {
    GitResult result;
    // BaseResolve and BaseCheck, which reads HEAD and the ref and nothing else. What was read before
    // a step failed is valid as well.
    ProjectGitStep failed_step;
    GitObjectId head_commit_id;
    bool is_head_unborn;
    ProjectGitHead head;
    bool is_ref_found;
    GitObjectId ref_commit_id;
    bool has_base_commit;               // false for a HEAD without a commit
    GitObjectId base_commit_id;
    bool is_tree_known;                 // the tree is `known_tree_id`: `base` was left empty
    // TabBaseLoad. Present: `diff_base` is filled unless is_blob_known. None: `problem` says why,
    // or is None for a file that belongs to another work tree.
    DiffBaseKind base_kind;
    ProjectGitProblem problem;
    GitResult problem_result;
    bool is_blob_known;
    // DiffCompute. The job reserves `hunks`, for ProjectGit.diff_hunk_limit hunks, and whoever
    // takes the job destroys it.
    DocumentDiffResult compute_result;
    Array<DiffHunk> hunks;
    // BaseCheck and ChangedFilesList: git_index_fingerprint when the job ended.
    uint64_t index_fingerprint;
    // ChangedFilesList, after Ok. The list is current when the git index it read is still the one
    // on disk and no index.lock was seen; only then `changed_list` is filled, and not even then
    // when it would equal `previous_list` item for item (is_list_unchanged).
    bool is_list_current;
    bool is_list_unchanged;
    // RefsList: in `refs_arena`; after LimitExceeded the list is cut and valid. The first
    // leading_ref_count refs are the ones the base picker shows in front of HEAD.
    GitRef *refs;
    uint32_t ref_count;
    uint32_t leading_ref_count;
};

enum struct ProjectGitRepositoryState : uint8_t {
    Unopened,     // the open job is not started yet: no job or no entry of the repository table was free
    Opening,
    Open,
    // The project's directory lies in no work tree, or there is a repository that could not be
    // opened, which the status line said once. Whenever a check is asked for, the project becomes
    // Unopened again: the repository may have been made or mended meanwhile.
    Absent,
    Unreadable,
};

enum struct ProjectGitBaseState : uint8_t {
    Unresolved,   // a resolve job is to be started: at first, after another choice, after a commit changed
    Resolving,
    Resolved,
    // `problem` says why. Resolved again when HEAD or the base ref change; a base that could not
    // be read (ObjectMissing, Unreadable) also with the next check that is_retry_wanted.
    Failed,
};

struct ProjectGit {
    ProjectGitRepositoryState repository_state;
    // Absent or Unreadable as the open job that ended last found it; Unopened before the first one
    // has ended and after one that opened the repository.
    ProjectGitRepositoryState found_repository_state;
    // In ProjectGitTables.repositories while Opening or Open, else INVALID_INDEX.
    uint32_t repository_index;
    uint32_t open_job_index;      // INVALID_INDEX when none runs
    // What the status line was told about the repository last, so that it is told once:
    // GitResult::Ok for nothing, NotARepository for a repository that was open and is gone.
    GitResult reported_open_result;
    bool has_been_open;
    // Why the repository cannot be read, while that is so; empty otherwise. An item of the status
    // line says that there is no diff, and project_git_open_base_picker says this text: no message
    // is written when it is found, because project_files reports the same repository then.
    uint8_t open_problem[PROJECT_GIT_OPEN_PROBLEM_SIZE_LIMIT];
    uint32_t open_problem_size;

    ProjectGitBaseChoice base_choice;
    ProjectGitBaseState base_state;
    // Why the last resolve job failed, None when it did not. Kept while the base is resolved again:
    // the items of the status line show it until then, and a problem is said once.
    ProjectGitProblem problem;
    GitResult problem_result;
    uint32_t resolve_job_index;   // INVALID_INDEX when none runs
    // The base in use, in ProjectGitTables.bases; INVALID_INDEX while there is none. It stays in use
    // while a new one is resolved.
    uint32_t base_index;
    // Incremented whenever base_index changes: a tab compares it with the one its base was looked
    // up for.
    uint64_t base_generation;
    // What the last resolve job read, which is what a later look at HEAD and the base ref is
    // compared with.
    GitObjectId head_commit_id;
    bool is_head_unborn;
    bool is_ref_found;
    GitObjectId ref_commit_id;
    bool has_base_commit;
    GitObjectId base_commit_id;
    // What the last resolve or check job read of HEAD.
    ProjectGitHead head;
    // A tab of the project may have something to do that no finished job of the part brings up:
    // the update looks at every tab of the project while this is set.
    bool has_waiting_tabs;

    // HEAD and the base ref are to be read again: set by a directory change at or below the git
    // directory or the common directory, by the window getting the focus, by the timer and by
    // project_git_request_check. The check job starts when no resolve job is wanted or running.
    // When HEAD cannot be read any more, the project lets go of its repository and opens it again.
    bool is_check_wanted;
    // The next check also reads again what could not be read (ObjectMissing, Unreadable): the base
    // of the project and the files at the base of its tabs. Set with is_check_wanted by everything
    // but the timer, so that a repository that stays damaged costs nothing while nothing changes.
    bool is_retry_wanted;
    uint32_t check_job_index;     // INVALID_INDEX when none runs
    // The watches of the part on the git directory and the common directory, where the watch of
    // the project (Project.watch_id) does not cover them; INVALID_INDEX for none.
    uint32_t watch_ids[PROJECT_GIT_WATCH_LIMIT];
    bool has_watches;             // the watches were made for the repository that is open
    bool has_project_watch;       // Project.watch_id named a watch when they were made
    bool has_reported_watch;      // the status line was told that a directory cannot be watched
    // StatusLine.message_sequence of that message when a refused watch was its reason
    // (platform_watch_is_refused), to take it back when the watch is started; 0 otherwise.
    uint32_t watch_message_sequence;

    // The changed files. The list that is shown, in ProjectGitTables.changed_lists; INVALID_INDEX
    // while there is none: no repository, no base, or the first run has not finished.
    uint32_t changed_list_index;
    uint32_t list_job_index;      // INVALID_INDEX when no run is under way
    // A run against the base in use has ended with a current list, which read the git index
    // `list_index_fingerprint`: what a later look at the git index is compared with.
    bool has_listed;
    uint64_t list_index_fingerprint;
    // A run is to be started, not before list_due_nanoseconds (app_time_nanoseconds).
    bool is_list_wanted;
    uint64_t list_due_nanoseconds;
    uint64_t list_wanted_nanoseconds;   // when the oldest request that waits was made
    // Runs in a row whose list was not current; and what the status line was told about the
    // list, so that it is told once.
    uint32_t list_retry_count;
    bool has_reported_list_lock;
    GitResult reported_list_result;
    // PROJECT_GIT_HASHED_FILE_SIZE_LIMIT and PROJECT_GIT_HASHED_SIZE_LIMIT unless a test changes them.
    uint64_t hashed_file_size_limit;
    uint64_t hashed_size_limit;
    // The hunks a comparison of a tab may have, at least one: DOCUMENT_DIFF_HUNK_LIMIT unless a
    // test changes it, which is how a test of a few lines gets a comparison beyond the limit.
    uint64_t diff_hunk_limit;
    // Runs that finished, and those of them whose list was not current: for tests and measurements.
    uint64_t list_run_count;
    uint64_t list_stale_run_count;
};

struct ProjectGitTab {
    // Tells the tab from the others that have had its entry of App.tabs: jobs carry it. Never 0.
    uint32_t id;
    // ProjectGit.base_generation of the base the file of the tab was looked up in, or is being
    // looked up in by the load job.
    uint64_t base_generation;
    // The path of the document as the tab saw it last, as its size and its line_hash: a document
    // gets a file, or another one, by a save as, and that file is looked up in the base.
    uint64_t path_hash;
    uint32_t path_size;
    uint32_t load_job_index;         // INVALID_INDEX when none runs
    // What the base in use gives the tab; Tab.diff gets it once the document is loaded.
    DiffBaseKind base_kind;
    ProjectGitProblem problem;       // why base_kind is None
    GitResult problem_result;
    // In ProjectGitTables.diff_bases; INVALID_INDEX for none. `diff_base_index` is what the hunks of
    // Tab.diff are against. `next_diff_base_index` was loaded for the base in use and takes its
    // place together with its first hunks, so that the hunks of the old base are shown until then.
    uint32_t diff_base_index;
    uint32_t next_diff_base_index;
    uint32_t compute_job_index;      // INVALID_INDEX when none runs
    // When the document of the tab was last seen changed, and when the last compute job started
    // (app_time_nanoseconds): what decides when the next one starts.
    bool has_seen_document;
    bool has_changed;
    bool has_computed;
    uint64_t seen_change_sequence;
    uint64_t changed_nanoseconds;
    uint64_t compute_started_nanoseconds;
    // The document at `refused_change_sequence` gave no hunks that could be used (too many lines):
    // nothing is computed until it changes.
    bool has_refusal;
    uint64_t refused_change_sequence;
    // The comparison whose hunks Tab.diff holds found more hunks than fit (DocumentDiffResult::
    // TooManyHunks): the last hunk holds every line below the others. The status line says so
    // beside the counts while it is true, "coarse diff: too many hunks", and a message says it
    // once, when a comparison first finds it; the comparisons that find it again while the
    // document is edited say nothing more.
    bool is_hunk_limit_reached;
    // AppDocument.saved_state_id as the tab saw it last: when it moves on, the document was saved
    // or loaded again and the changed files are listed again.
    bool has_seen_saved_state;
    uint64_t seen_saved_state_id;
    // What ToggleGhostRows chose for the tab; until then the tab follows the settings.
    bool has_ghost_rows_choice;
    bool should_show_ghost_rows;
    // The lines of the hunks of Tab.diff as the status line shows them: `line_counts` are those of
    // the hunks at counted_hunks_generation. A count that is under way has seen the hunks in front
    // of counting_hunk_index, which are those of counting_hunks_generation.
    bool has_line_counts;
    ProjectGitLineCounts line_counts;
    uint64_t counted_hunks_generation;
    bool is_counting;
    ProjectGitLineCounts counting_line_counts;
    uint64_t counting_hunk_index;
    uint64_t counting_hunks_generation;
};

// As project_files_create and project_files_destroy (app/project_files.h). Destroy lets go of the
// repository entry of the project, which is closed at once or when the last job that reads it was
// taken.
void project_git_create(App *app, uint32_t project_index);
void project_git_destroy(App *app, uint32_t project_index);
// A tab was created: its view and its diff exist, the diff has DiffBaseKind::None, and its
// document may still be loading (AppDocument.is_loaded). The part loads the base when it can and
// sets it with document_diff_set_base.
void project_git_create_tab(App *app, uint32_t tab_index);
// The tab is about to be destroyed. The part requests cancellation of its jobs for the tab; what
// it lent to them (a DiffBase) it keeps until the last of them was taken.
void project_git_destroy_tab(App *app, uint32_t tab_index);
// The file as it is at the base of the tab's project, for document_diff_refine and the editor
// area; null when nothing is compared or the file is not in the base. Valid for the frame.
const DiffBase *project_git_tab_diff_base(const App *app, uint32_t tab_index);

// As the functions of the same names in app/project_files.h.
//
// The update starts the jobs that are due and installs nothing itself. Its work on the main loop
// thread: a few comparisons per project; the same per tab of a project while one of its tabs waits
// for its document, its base or the time of its next compute job (ProjectGit.has_waiting_tabs),
// at most APP_TAB_LIMIT tabs; and for the active tab document_diff_follow, which is bounded there.
// Starting a compute job takes a snapshot of the document, O(pieces), 4 ms at DOCUMENT_PIECE_LIMIT.
// The handler of a compute job installs its hunks with document_diff_take_hunks, which does not
// copy them; returning the memory of the hunks they replace takes up to half a millisecond at
// DOCUMENT_DIFF_HUNK_LIMIT. Everything proportional to a file
// or to the repository is in the jobs: opening (a constant number of files), resolving (the
// commits up to the merge base, the trees of the base), checking (HEAD and one ref), loading a
// base (one object, decoded and hashed line by line) and computing (document_diff_compute).
//
// Ghost rows above the first line of a document stand where a view that begins at that line does
// not show them. When a compute job brings such rows to a tab that had none and the view of the tab
// is still as it was opened (it begins at the first line, and its one caret stands there with
// nothing selected), the view goes to the first of them. A view that the user has moved stays
// where it is, and so does every view whose tab had such rows already. The view of a removed
// file, whose document is empty, goes to its ghost rows whenever its hunks come.
void project_git_update(App *app);
void project_git_execute_job(Job *job);
void project_git_handle_job(App *app, uint32_t job_index);
void project_git_handle_directory_change(App *app, const PlatformEvent *event);

// Sets what the project is compared with and resolves the base again; the base in use stays until
// the new one is there. For the base picker and the session. False, with nothing changed, when the
// ref name is empty or longer than PROJECT_GIT_REF_NAME_SIZE_LIMIT. A project without a
// repository keeps the choice and does nothing with it.
bool project_git_set_base_choice(App *app, uint32_t project_index, const ProjectGitBaseChoice *choice);

// For the session: the base choice of a project (Project.git.base_choice) as one line of text,
// and back. The text is "head", or "tip" or "merge-base", a space, "branch", "remote-branch" or
// "tag", a space, and the name of the ref, which holds no space (git allows none):
// "merge-base remote-branch origin/main". At most PROJECT_GIT_BASE_CHOICE_TEXT_SIZE_LIMIT bytes.
// Parsing returns false and leaves `choice` zero-filled, which is HEAD, for any other text: an
// unknown word, a name that is empty, too long or holds a space or a control code. What is parsed
// goes to project_git_set_base_choice; a ref that no longer exists is said there, when it is resolved.
// project_git_append_session_text and project_git_restore_session_text (app/session.h) are the
// two for the choice of a project: HEAD, which is where a project starts, is kept as no text, and
// a text that cannot be parsed leaves the project at HEAD.
constexpr uint32_t PROJECT_GIT_BASE_CHOICE_TEXT_SIZE_LIMIT = PROJECT_GIT_REF_NAME_SIZE_LIMIT + 32;
void project_git_base_choice_append_text(StringBuilder *text, const ProjectGitBaseChoice *choice);
bool project_git_base_choice_parse(String text, ProjectGitBaseChoice *choice);

// Asks for HEAD and the base ref of the project to be read again in a job; when a commit differs
// from the one in use, the base is resolved again. A project without a repository looks for one
// again.
void project_git_request_check(App *app, uint32_t project_index);

// Appends the words for a GitResult that is not Ok: "an object is missing", "it is damaged".
void git_result_append_message(StringBuilder *message, GitResult result);
// Appends why there is no diff: "the base ref no longer exists; choose another base". `result` is
// the GitResult kept beside an Unreadable problem; `repository`, which may be null, says whether a
// missing object is missing on purpose.
void project_git_append_problem(StringBuilder *message, ProjectGitProblem problem, GitResult result,
                                const GitRepository *repository);

// The changed files.
//
// A run is started for a project with a base: when the base was resolved; PROJECT_GIT_LIST_QUIET_
// NANOSECONDS after the last DirectoryChange of the project's watch outside the git directory;
// when a check finds another git_index_fingerprint than the one of the list shown (a check runs
// after a change in the git directory, when the window gets the focus and on the timer); when a
// document of the project was saved or loaded again; and on project_git_request_changed_files.
// One run at a time: what is asked for during a run starts the next one when it has finished.
// The list of a run that was not current is dropped, the list shown stays, and the run is repeated
// as PROJECT_GIT_LIST_RETRY_LIMIT says. A run that fails says so once and the list shown stays.
// A project without a base shows no list.
//
// Main loop thread: O(1) per project and frame, and O(1) to show a new list; the walk, the
// hashing, the copy of the list and its comparison with the one shown are in the job. A directory
// that keeps changing (a build writing into an ignored directory) costs one run every
// PROJECT_GIT_LIST_WAIT_NANOSECONDS_LIMIT, on a worker thread.

// What the side panel draws. `items` and what they point to are valid until the next frame
// handles finished jobs; who keeps anything across frames keeps `generation` with it and starts
// over when it differs, or lends the list to a job (project_git_lend_changed_list).
struct ProjectGitChangedFiles {
    const GitChangedFile *items;   // ascending by path as unsigned bytes; paths relative to the work tree
    uint32_t count;
    // 0 while no list is shown; otherwise different for every list that was ever shown.
    uint64_t generation;
    bool is_truncated;             // the list ends early at a limit of git/git_changed_files.h
    uint32_t unverified_count;     // items listed as modified without having been read
    bool is_listing;               // a run is under way or due: the list may be replaced soon
    // The directory of the project relative to the work tree, without a "/" at its end; empty for
    // the work tree itself. Every item path lies below it.
    String directory_path;
};

// O(1).
ProjectGitChangedFiles project_git_changed_files(const App *app, uint32_t project_index);
// For a job of another part that reads the list shown: lends it to the job until the main loop
// thread, when it has taken the job, gives it back, also when the project was closed meanwhile.
// Null when no list is shown. O(1).
const ProjectGitChangedList *project_git_lend_changed_list(App *app, uint32_t project_index);
void project_git_return_changed_list(App *app, const ProjectGitChangedList *list);
// Lists the changed files again, at once: for a command that refreshes.
void project_git_request_changed_files(App *app, uint32_t project_index);

// How a path of the project differs from the base, for the colors of the files tree.
enum struct ProjectGitPathState : uint8_t {
    Unchanged,      // also: no list is shown, or the path is not one of the work tree
    Added,          // these five as GitChangeKind
    Untracked,
    Modified,
    Removed,
    Conflicted,
    HoldsChanges,   // a directory with changed files below it
};

// `relative_path` is relative to the project directory, as project_file_index_path gives it; the
// empty path is the project directory. A path at or below an untracked directory that is listed
// as a whole is Untracked. Looked up in the list shown by bisection, once for the path and once
// for each directory above it: O(components * log(count)) path comparisons. In a repository that
// is_case_insensitive a path that is not found as it is spelled is looked up once more ignoring
// the case of ASCII letters. `scratch` holds the path in git's spelling during the call and is
// left as it was found; when it is full the answer is Unchanged.
ProjectGitPathState project_git_path_state(const App *app, uint32_t project_index, String relative_path, Arena *scratch);

// Opens the changed file `changed_file_index` of the list shown in a tab of the project, like any
// other file: tab_open, or with `is_preview` tab_open_preview. A removed file has nothing on disk:
// it gets a tab with an empty, read-only document (app_document_open_removed) whose base is the
// file as the base has it, so that its lines are ghost rows; the title of the tab says
// "(removed)". False with a message when it cannot be opened: an untracked directory that is
// listed as a whole, a limit of the tabs. Resolves the path on the calling thread: a few system
// calls.
bool project_git_open_changed_file(App *app, uint32_t project_index, uint32_t changed_file_index, bool is_preview);

// The base picker.
//
// Opens the popup for the project and gives it the keyboard focus (Focus::BasePicker); a job on
// the short lane of the repository lists the refs, so the list does not wait for a run of the
// changed files, and a tab that asks for its base meanwhile waits for the list (git_refs_list
// states what that costs; the job is cancelled when the popup closes). False with a message when
// the project has no open repository; of a repository that cannot be read the message says why.
// While the popup is open:
//   - text goes into its field and filters the rows; Command+V pastes, Command+C and Command+X
//     copy and cut the selected text, the other editing keys are those of ui_text_field_handle_key;
//   - Up, Down, PageUp, PageDown, Home and End (without Command, Option or Shift) move the selected
//     row, and so do Command+Up and Command+Down, to the first and the last row as in quick open;
//   - Tab switches between "merge base", which is what a ref gives when the popup opens unless
//     the choice in effect is the tip of a ref, and "tip"; so does a press on one of the two buttons;
//   - Return, or a press on a row, chooses: HEAD, or the ref of the row as merge base or as tip
//     (project_git_set_base_choice), and closes the popup;
//   - Escape, the key of the command ChooseBase, or a press outside the popup, closes it and
//     changes nothing.
// Each row names its kind in dim text ("the last commit", "branch", "remote branch", "tag") and
// the choice in effect is marked. The popup closes when its project is closed or loses its
// repository. Closing gives the focus back to whoever had it when the popup opened, the
// side panel or the find strip when they can still take it, and else to the editor area.
//
// Costs per frame while it is open: PROJECT_GIT_PICKER_FILTER_WORK_LIMIT for the filter until
// every row was looked at, and the rows that are visible, PROJECT_GIT_PICKER_LIST_ROW_COUNT at
// most, are drawn. A key that moves the selection is O(1).
bool project_git_open_base_picker(App *app, uint32_t project_index);
void project_git_close_base_picker(App *app);
// Moves the refs that the base picker shows in front of HEAD (ProjectGitBasePicker) to the front
// of `refs` and returns how many they are; they and the others keep the order they had.
// O(ref_count); the job that lists the refs calls it.
uint32_t project_git_picker_order_refs(GitRef *refs, uint32_t ref_count);

// A KeyPress, TextInput or TextComposition, before the core looks at it. True when the part took
// it, which it does only while it has the keyboard focus (App.focus is Focus::BasePicker).
bool project_git_handle_key(App *app, const PlatformEvent *event);
// ChooseBase, NextHunk, PreviousHunk and ToggleGhostRows. False when the command is not carried
// out; the part then has said why in the status line, or it is nothing worth a message.
bool project_git_handle_command(App *app, Command command);
// The hunk commands act on the active tab when its document is loaded:
//   NextHunk, PreviousHunk   put the caret at the start of the first line of the nearest hunk
//       whose line is below, or above, the line of the main caret, as the only selection. The
//       line of a hunk is its first document line; of a hunk that only removes lines it is the
//       line the removed lines stand in front of, and the last line when they were at the end of
//       the document. The row of the line is scrolled to a third of the viewport below its top,
//       so that ghost rows above it are seen. Behind the last hunk the command goes on at the
//       first and in front of the first at the last, with a message. Without hunks it says why
//       and does nothing. O(log hunks) and what view_scroll_by costs for a third of the viewport.
//   ToggleGhostRows          shows or hides the ghost rows of the tab, which follows
//       Settings.should_show_ghost_rows until the command is used on it first.
// Whether the editor area of the tab shows ghost rows: the choice of the tab, or the setting.
bool project_git_tab_shows_ghost_rows(const App *app, uint32_t tab_index);

// The state to show: while a project whose repository was Absent or Unreadable is looked at again
// (Unopened, Opening), what was found before. A look that finds Absent again draws no frame.
ProjectGitRepositoryState project_git_shown_repository_state(const ProjectGit *git);
// The items of the status line, for the active project. While its repository cannot be read there
// is one, "no diff: the repository is unreadable", a button as the base item is. When its
// repository is open:
//   - what HEAD names: the branch, "main", or "detached 1a2b3c4";
//   - the base, "base: HEAD", "base: main", "base: main (merge base)": a button that opens the
//     base picker, in the warning color while the base cannot be resolved. For a HEAD without a
//     commit, against which every line counts as added, it is "base: HEAD (no commit yet)";
//   - for the active tab, when its document has a file in the work tree: "+12 ~3 -5", the lines
//     its hunks add, modify and remove (ProjectGitLineCounts) in the colors of the hunk markers;
//     "comparing" while the base or the first hunks are awaited; or why there is no diff,
//     "no diff: stored in Git LFS". Behind the counts, in the warning color,
//     "coarse diff: too many hunks" while ProjectGitTab.is_hunk_limit_reached.
// The lines are counted once per DocumentDiff.hunks_generation, at most
// PROJECT_GIT_COUNTED_HUNK_LIMIT hunks per frame; until a count has finished the item shows the
// counts before it. O(1) besides.
void project_git_add_status_items(App *app);
// The counts the status line shows for the tab. False while there are none: no diff, or the first
// count has not finished. Counts only for the active tab, while the status line is drawn.
bool project_git_tab_line_counts(const App *app, uint32_t tab_index, ProjectGitLineCounts *counts);
// The base picker popup, when it is open: drawn over the whole window, after everything else.
void project_git_draw(App *app, Rectangle rectangle);
