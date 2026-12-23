#pragma once

#include "app/command.h"
#include "app/job_kind.h"
#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"
#include "platform/platform.h"

struct App;
struct Job;

// The files of a project: for every project a ProjectFileIndex of the directories and files below
// the project's directory, built by jobs and kept current through a directory watch. The side
// panel draws it as a tree and quick open searches it.
//
// What is listed: everything below the project directory except entries named ".git" (in any
// case of its letters on a volume that ignores case) and the content of ignored directories. An
// ignored directory is an entry that is not listed, unless it was requested
// (project_files_add_requested_directory). Symbolic links are entries and are never followed.
//
// What is ignored: an entry is ignored by the rules (git/git_ignore.h) of the git work tree it
// lies in, as `git check-ignore --no-index` in that work tree tells it: the git index is not
// read, so a tracked file that matches a rule counts as ignored. Everything below an ignored
// directory is ignored. The work tree of the project directory is found with git_work_tree_find. A
// directory inside the project that holds its own ".git" (a nested clone, a submodule) is listed
// like any other, and is itself judged by the rules of the work tree around it; what lies below
// it is judged by its own rules alone. Nothing is ignored outside a work tree, in a work tree
// whose repository cannot be opened, and when the project directory is itself ignored in its work
// tree (ProjectFileIndex.is_repository_unreadable tells the second). Rules are read again when the
// watch reports their directory. Rules that lie outside the project directory (the user's global
// excludes file; the .gitignore files, info/exclude and configuration of a work tree around the
// project) are compared at the start of every build, and a build starts whenever the window gets
// the focus: a change of them shows then at the latest.
//
// State: ProjectFiles, one per project (Project.files), and the indexes (App.project_file_indexes).
// Only this part writes them; the side panel and quick open read them through the functions below.

// The limits of one index. A build that reaches one ends in an index that says so
// (ProjectFileIndex.is_truncated, ProjectFileEntry.is_truncated) and never in a failure.
constexpr uint32_t PROJECT_FILE_ENTRY_LIMIT = 1u << 20;
constexpr uint64_t PROJECT_FILE_NAMES_SIZE_LIMIT = 32ull << 20;
constexpr uint32_t PROJECT_FILE_DIRECTORY_ENTRY_LIMIT = 1u << 18;
// Entries deeper than this many directories below the project directory are not listed.
constexpr uint32_t PROJECT_FILE_DEPTH_LIMIT = 128;
// A build that has run for this long reads no further directory and delivers what it has; the
// directories it did not reach are not listed, the index is not complete, and the next build,
// which starts at once, takes over what is there and goes on. Every build reads at least one.
// The limit holds until a project has a complete index: from then on a build runs to its end, so
// that a complete index is never replaced by a part of the next one.
constexpr uint64_t PROJECT_FILE_BUILD_NANOSECONDS_LIMIT = 250000000;
// No path of an entry, relative to the project directory, is longer: a directory whose absolute
// path does not fit into PATH_MAX is not listed.
constexpr uint64_t PROJECT_FILE_PATH_SIZE_LIMIT = 2048;
// Work trees nested inside one another on the way down to a directory, counting the one the
// project directory lies in. Every listed directory can be one, so the limit is never reached.
constexpr uint32_t PROJECT_FILE_WORK_TREE_DEPTH_LIMIT = PROJECT_FILE_DEPTH_LIMIT;
constexpr uint32_t PROJECT_FILE_REQUESTED_DIRECTORY_LIMIT = 64;
constexpr uint64_t PROJECT_FILE_REQUESTED_TEXT_SIZE_LIMIT = 16384;
// Changed directories that wait for the next build; beyond either limit everything is listed again.
constexpr uint32_t PROJECT_FILE_CHANGED_DIRECTORY_LIMIT = 256;
constexpr uint64_t PROJECT_FILE_CHANGED_TEXT_SIZE_LIMIT = 32768;
// A build starts when nothing has changed for the first time, or when the oldest change has
// waited for the second, so that a directory that changes without pause is still listed.
constexpr uint64_t PROJECT_FILE_QUIET_NANOSECONDS = 200000000;
constexpr uint64_t PROJECT_FILE_WAIT_NANOSECONDS_LIMIT = 2000000000;
// A project whose directory has no watch (Project.watch_id is INVALID_INDEX, or
// Project.is_watch_refused) is listed again when the window gets the focus and then this often
// while it has it; the status line says so once.
constexpr uint64_t PROJECT_FILE_REFRESH_NANOSECONDS = 5000000000;
// Indexes that exist at one time: for each project the one in use and the one being built, and
// those that jobs of other parts still read. A build that finds none free waits.
constexpr uint32_t PROJECT_FILE_INDEX_LIMIT = 64;

enum struct ProjectFileKind : uint8_t {
    File,           // everything that is neither of the others: also a socket, a pipe, a device
    Directory,
    SymbolicLink,   // whatever it points to
};

// 16 bytes. Entries stand in depth-first order: an entry is followed by its descendants, so the
// entries below entry i are those from i + 1 up to end_index. The entries of one directory are
// sorted: directories first, then everything else; names compared ignoring ASCII case, then by
// bytes. Entry 0 (PROJECT_FILE_ROOT_INDEX) is the project directory, with an empty name.
struct ProjectFileEntry {
    uint32_t name_offset;    // in ProjectFileIndex.names; the names stand in the order of the entries
    uint32_t parent_index;   // INVALID_INDEX for the project directory
    uint32_t end_index;      // one behind the last descendant; the entry's own index + 1 without any
    uint16_t name_size;
    uint8_t depth;           // 0 for the project directory
    ProjectFileKind kind : 2;
    // By the ignore rules, or because it lies below an ignored directory.
    bool is_ignored : 1;
    // The flags below are set for directories only.
    // Its entries are in the index (all of them unless is_truncated). A directory that is not
    // listed is ignored and not requested, or is_truncated, or is_unreadable, or was not reached
    // by a build that ran out of time (ProjectFileIndex.is_complete is false then).
    bool is_listed : 1;
    // A limit kept entries of this directory out of the index: it has more than
    // PROJECT_FILE_DIRECTORY_ENTRY_LIMIT, the index is full, or it lies at PROJECT_FILE_DEPTH_LIMIT.
    bool is_truncated : 1;
    // It could not be opened or read: no permission, removed meanwhile, or its path is too long.
    bool is_unreadable : 1;
};

static_assert(sizeof(ProjectFileEntry) == 16);

constexpr uint32_t PROJECT_FILE_ROOT_INDEX = 0;

// What a build keeps of the rules that begin in a directory, to notice that they changed: of its
// .gitignore and, for a work tree nested in the project, of what else its rules are made of.
struct ProjectFileIgnoreFile {
    uint32_t entry_index;   // of the directory
    bool is_work_tree;
    uint64_t fingerprint;
};

// Immutable once built, so the main loop thread and jobs read it at the same time without a lock.
// A zero-filled index has no entries and is what a project has before its first build finishes.
struct ProjectFileIndex {
    Arena arena;               // holds exactly the four arrays below
    // Different for every index that was ever built in this process; 0 for the zero-filled one. An
    // entry index is meaningful only together with the generation of the index it came from.
    uint64_t generation;
    const ProjectFileEntry *entries;
    uint32_t entry_count;
    // For the next build: the file serial number of every entry, by which it tells a directory
    // that was moved to the name of another one; 0 for the project directory.
    const uint64_t *file_ids;
    const uint8_t *names;
    uint64_t names_size;
    uint32_t directory_count;  // entries of kind Directory, with the project directory
    // Directories this build opened and read; the other listed ones were taken over from the
    // previous index.
    uint32_t read_directory_count;
    // False when the build ran out of time: directories are still missing and a build is running
    // or about to run that adds them.
    bool is_complete;
    // An entry is_truncated: the index holds less than what is on disk and says where.
    bool is_truncated;
    // The project directory lies in a git work tree whose rules were applied.
    bool has_ignore_rules;
    // The rules reached a limit of git/git_ignore.h: some entry may count as not ignored that is.
    // The build after such an index takes nothing over from it.
    bool is_ignore_truncated;
    // The project directory lies in a git work tree whose repository cannot be opened: nothing is
    // ignored.
    bool is_repository_unreadable;
    // For the next build: what the rules outside the project directory were made of, and the
    // rules that begin inside it, ascending by entry_index.
    uint64_t ignore_fingerprint;
    const ProjectFileIgnoreFile *ignore_files;
    uint32_t ignore_file_count;
};

// Reading an index. An entry is index->entries[entry_index] for entry_index < entry_count; none of
// these functions is called with another entry_index.
// O(1).
String project_file_index_name(const ProjectFileIndex *index, uint32_t entry_index);
// The first entry of a directory, or INVALID_INDEX when it has none in the index. O(1).
uint32_t project_file_index_first_child(const ProjectFileIndex *index, uint32_t entry_index);
// The entry that follows in the same directory, or INVALID_INDEX behind the last. O(1). A whole
// directory is walked as
//     for (child = first_child(index, directory); child != INVALID_INDEX; child = next_sibling(index, child))
// and the visible rows of a tree with collapsed directories by going on at end_index instead of
// index + 1 behind a collapsed one.
uint32_t project_file_index_next_sibling(const ProjectFileIndex *index, uint32_t entry_index);
// The path relative to the project directory, "src/text/utf8.cpp", empty for the project directory.
// False when `path_capacity` is too small; PROJECT_FILE_PATH_SIZE_LIMIT always holds it.
// O(depth + size of the path).
bool project_file_index_path(const ProjectFileIndex *index, uint32_t entry_index, uint8_t *path, uint64_t path_capacity,
                             uint64_t *path_size);
// The entry of a path relative to the project directory, compared byte for byte; the empty path is
// the project directory. INVALID_INDEX when the index has no such entry. Searches level by level,
// each level by bisection: O(components * log2(entry_count) * PROJECT_FILE_DEPTH_LIMIT) name
// comparisons at worst, about 20 per component in a tree that is not degenerate.
uint32_t project_file_index_find(const ProjectFileIndex *index, String relative_path);

// A directory that changed since `previous` was built. With is_subtree_changed nothing at or below
// it is taken from `previous`.
struct ProjectFileChange {
    String directory;   // relative to the project directory; empty for the project directory
    bool is_subtree_changed;
};

struct ProjectFileLimits {
    uint32_t entry_limit;             // at most PROJECT_FILE_ENTRY_LIMIT
    uint64_t names_size_limit;        // at most PROJECT_FILE_NAMES_SIZE_LIMIT
    uint32_t directory_entry_limit;   // at most PROJECT_FILE_DIRECTORY_ENTRY_LIMIT
    uint32_t depth_limit;             // at most PROJECT_FILE_DEPTH_LIMIT
    uint64_t build_nanoseconds_limit;
};

// The limits named by the constants above.
ProjectFileLimits project_file_limits_default();

struct ProjectFileIndexRequest {
    String project_path;                  // resolved
    // Null for a build from nothing. Otherwise an index of the same project directory, built
    // under these limits or under smaller ones: every directory of it that is listed whole and is
    // not named by `changes` is taken over without a system call. A directory on the way down to
    // a changed one costs one open() when ignore rules apply, and the opening of its repository
    // when it is a nested work tree. When the rules outside the project directory differ from the
    // ones `previous` was built with, or the rules that begin in a changed directory differ (its
    // .gitignore; for a work tree its info/exclude, global excludes file and configuration),
    // everything they reach is listed again. With more than PROJECT_FILE_CHANGED_DIRECTORY_LIMIT
    // changes, and from a `previous` that is_ignore_truncated, nothing is taken over: everything
    // is listed and `previous` is only compared with.
    const ProjectFileIndex *previous;
    const ProjectFileChange *changes;
    uint32_t change_count;
    const String *requested_directories;  // relative paths of ignored directories to list
    uint32_t requested_directory_count;
    ProjectFileLimits limits;
    uint64_t generation;                  // for the new index
};

enum struct ProjectFileBuildResult : uint8_t {
    Built,
    // The build found exactly what `previous` holds: `previous` stays the index of the project
    // and keeps its generation, so that nothing that shows it starts over. Decided without a
    // walk when `changes` name nothing that `previous` lists and the rules outside the project
    // directory are the same (a build inside an ignored directory). A change inside a ".git" lists
    // the one directory that holds it again, because the rules of its work tree may differ.
    Unchanged,
    Cancelled,
    ScratchFull,
};

// Builds an index; for jobs. `scratch` is used for the state of the walk, 16 KB, and the rules of
// the work trees on the way down, 17 KB each, and is left as it was found. The working memory of
// the walk is reserved and released by the call: 80 bytes of address space per entry of the entry
// limit and twice the names limit, of which only what the project needs is touched. After every
// result but Built `index` is zero-filled. Every other trouble (a directory that cannot be read,
// a project directory that is gone, a limit) is a state of the index.
// Worst case: one open(), one pass of readdir() and one sort, O(n log n) name comparisons, per
// listed directory, and git_ignore_is_ignored once per entry of a directory that is listed anew;
// O(entry_count) without a system call for what is taken over. A directory that a limit keeps
// from being listed is opened and read up to its first entry, to tell whether anything was cut.
// Cancellation is looked at before every directory, every 1024 entries read of one and every 64
// names its rules are applied to, so the longest stretch without a look is the sort of
// PROJECT_FILE_DIRECTORY_ENTRY_LIMIT names. A directory is read whole or not at all, so a build
// passes its time limit by at most the reading, the sort and the rules of one directory.
ProjectFileBuildResult project_file_index_create(ProjectFileIndex *index, const ProjectFileIndexRequest *request,
                                                 Arena *scratch, JobControl *control);
void project_file_index_destroy(ProjectFileIndex *index);

enum struct ProjectFilesJobKind : uint8_t {
    Build = JOB_KIND_PROJECT_FILES_FIRST,   // project_file_index_create
    Release,                                // project_file_index_destroy of a large index nobody holds any more
};

// What a job of this part reads and writes, beside Job.arena. A job reads nothing else. Release
// uses `index` and `pool_index` only.
struct ProjectFilesJobParameters {
    uint32_t project_generation;      // Project.generation when the job was started
    ProjectFileIndexRequest request;  // what it points to is in the job's arena, except `previous`
    uint32_t previous_pool_index;     // of request.previous, lent to the job; INVALID_INDEX without
    ProjectFileIndex *index;          // what the job fills or destroys: the entry `pool_index` of the indexes
    uint32_t pool_index;
};

struct ProjectFilesJobResult {
    ProjectFileBuildResult result;
};

// The indexes of all projects. An entry is in use while it has holders: the project whose index
// it is, the build job that fills it or reads it as `previous`, and every job of another part it
// was lent to. The last holder to let go destroys it, or passes it to a Release job, which holds
// it until it is destroyed.
struct ProjectFileIndexPool {
    ProjectFileIndex items[PROJECT_FILE_INDEX_LIMIT];
    uint32_t holder_counts[PROJECT_FILE_INDEX_LIMIT];
    uint64_t generation;   // of the index built last
};

struct ProjectFiles {
    bool is_created;           // false in the zero-filled state, in which the indices below mean nothing
    uint32_t pool_index;       // of the index in use; INVALID_INDEX before the first build finishes
    uint32_t build_job_index;  // INVALID_INDEX while no build runs
    ProjectFileLimits limits;  // of the builds; the defaults unless a test changes them

    // What changed since the running build was started, or since the last one finished.
    bool has_changes;
    bool is_everything_changed;          // the next build takes nothing from the index in use
    bool should_build_at_once;           // without waiting for the changes to pause
    uint64_t first_change_nanoseconds;   // app_time_nanoseconds of the oldest change that waits
    uint64_t last_change_nanoseconds;
    uint32_t changed_count;
    uint32_t changed_offsets[PROJECT_FILE_CHANGED_DIRECTORY_LIMIT];   // into changed_text
    uint32_t changed_sizes[PROJECT_FILE_CHANGED_DIRECTORY_LIMIT];
    bool changed_is_subtree[PROJECT_FILE_CHANGED_DIRECTORY_LIMIT];
    // Open addressing by the hash of the path: index into the arrays above + 1, 0 for a free slot.
    uint16_t changed_slots[2 * PROJECT_FILE_CHANGED_DIRECTORY_LIMIT];
    uint32_t changed_text_size;
    uint8_t changed_text[PROJECT_FILE_CHANGED_TEXT_SIZE_LIMIT];

    uint32_t requested_count;
    uint32_t requested_offsets[PROJECT_FILE_REQUESTED_DIRECTORY_LIMIT];   // into requested_text
    uint32_t requested_sizes[PROJECT_FILE_REQUESTED_DIRECTORY_LIMIT];
    uint32_t requested_text_size;
    uint8_t requested_text[PROJECT_FILE_REQUESTED_TEXT_SIZE_LIMIT];

    // The window had the focus when the part last looked: getting it starts a build.
    bool was_window_focused;
    // For a project without a watch: how often and when next it is listed again.
    uint64_t refresh_nanoseconds;        // PROJECT_FILE_REFRESH_NANOSECONDS unless a test changes it
    uint64_t next_refresh_nanoseconds;

    // What the status line was told about the index in use, so that it is said once.
    bool is_truncation_reported;
    bool is_unreadable_reported;
    bool is_ignore_truncation_reported;
    bool is_repository_unreadable_reported;
    uint64_t build_count;      // builds that finished, for tests and measurements
};

// The index in use of a project: never null, with no entries before the first build finishes.
// Valid until the next frame handles finished jobs; who keeps entry indices across frames keeps
// the generation with them and starts over when it differs. O(1).
const ProjectFileIndex *project_files_index(const App *app, uint32_t project_index);
// A build runs or is about to start: the index in use is about to be replaced. O(1).
bool project_files_is_building(const App *app, uint32_t project_index);

// For a job of another part that reads an index: lends the index in use of the project to the
// job, which may read it from its worker thread until the main loop thread, when it has taken the
// job, gives it back with project_files_return_index, also when the project was closed
// meanwhile. Null when the project has no index yet. O(1).
const ProjectFileIndex *project_files_lend_index(App *app, uint32_t project_index);
void project_files_return_index(App *app, const ProjectFileIndex *index);

// The user expands an ignored directory: from the next build on, which starts at once, the
// directory `relative_path` is listed although it is ignored (its entries; a directory below it
// is requested on its own). False with a message in the status line when
// PROJECT_FILE_REQUESTED_DIRECTORY_LIMIT directories or PROJECT_FILE_REQUESTED_TEXT_SIZE_LIMIT
// bytes of their paths are requested already, after the requests whose directories are gone from
// the index were dropped. True when it is requested already. O(requested directories), and one
// project_file_index_find for each when a limit is reached.
bool project_files_add_requested_directory(App *app, uint32_t project_index, String relative_path);
// The user collapses it: later builds do not list it any more. O(requested directories).
void project_files_remove_requested_directory(App *app, uint32_t project_index, String relative_path);
bool project_files_is_directory_requested(const App *app, uint32_t project_index, String relative_path);
// Lists everything again, at once, taking nothing over from the index in use: for a command that
// refreshes. The index in use stays, with its generation, when the build finds exactly what it
// holds. O(1).
void project_files_rebuild(App *app, uint32_t project_index);

// Called when the project `project_index` was added, after its Project is filled in; and before
// it is removed, when none of its tabs exists any more. Destroy requests cancellation of the
// part's jobs for the project and leaves the state zero-filled; a job of the project that is
// taken later finds Project.is_used false, or another project in its place: jobs carry
// Project.generation to tell.
void project_files_create(App *app, uint32_t project_index);
void project_files_destroy(App *app, uint32_t project_index);
// Once per frame, after the events and the finished jobs of the frame were handled and before
// anything is drawn. Bounded work only (AGENTS.md rule 7). To be called again without an event,
// the part calls app_request_frame; to be called at a time, app_request_frame_at.
// Here: O(APP_PROJECT_LIMIT), and for a project whose build starts the copy of its changed and
// requested directories, at most PROJECT_FILE_CHANGED_TEXT_SIZE_LIMIT +
// PROJECT_FILE_REQUESTED_TEXT_SIZE_LIMIT bytes.
void project_files_update(App *app);
// On a worker thread, for a job whose kind is in the range of this part. Reads the job's
// parameters and what they point to, writes its result and arena, looks at job->control.
void project_files_execute_job(Job *job);
// On the main loop thread, for a finished job of this part, exactly once per started job, also
// when it was cancelled and while the application closes (App.is_closing: free what the result
// owns, start nothing). The core releases the job afterwards.
// Here: O(1). The index that is replaced is released: unmapped at once when it is small, by a job
// of its own when it is large. A build of a project that is still there which was cancelled is
// started again at once; one that found the scratch arena full says so in the status line and is
// started again by the next change. Either way the next build takes nothing over from the index
// in use, because what the lost build was told is gone.
void project_files_handle_job(App *app, uint32_t job_index);
// For every DirectoryChange event, whatever watch it names: the part looks at event->watch_id.
// The watch on the directory of a project is Project.watch_id, which the core owns. event->text is
// valid during the call only.
// Here: O(APP_PROJECT_LIMIT + size of the path); the directory joins the changed directories of
// its project.
void project_files_handle_directory_change(App *app, const PlatformEvent *event);
