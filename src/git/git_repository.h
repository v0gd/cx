#pragma once

#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"

// Read-only access to a git repository on disk. Nothing in src/git writes inside a git directory,
// creates a lock file or runs the git program, so it can never interfere with git commands the user
// runs. Files it reads may be replaced by git at any moment, and the volume they are on may go
// away: every file is read with read() or pread() through a descriptor, never mapped, so a reader
// copes by reporting a GitResult and never by stopping the process.
//
// A GitRepository is used by one thread at a time; the exception is a function that takes it as
// const, which reads only its path members and flags. git_repository_open may be called any number
// of times for one repository and the values share nothing. The application keeps two per project,
// one for the long calls (git_changed_files_list, git_tree_list_files, git_merge_base) and one for
// the short ones, git_refs_list among them, and queues its jobs per value.
//
// Every function that is given a GitRepository or a path to look at reads files, so it is called
// from a job, however short it is: git_head_read, git_ref_read and git_index_fingerprint make a
// constant number of system calls, but a disk or a network volume decides how long those take, and
// the first two read packed-refs again when it was replaced. The main loop thread may call what
// touches no file (git_object_id_equals, _is_zero, _parse and _format, git_tree_files_find,
// git_blob_is_lfs_pointer, git_path_precompose) and git_repository_close, which closes at most
// 2 * GIT_OPEN_PACK_LIMIT descriptors and releases memory.
//
// Changes made by git are noticed by reading again: when the directory watch reports a change at or
// below git_directory_path or common_directory_path (for linked work trees and submodules they lie
// outside the project directory, so the application watches them too) and on a timer, a job calls
// git_head_read and git_ref_read for the base and compares the commits with the ones in use. The
// changed files are listed again when git_index_fingerprint differs from the one of the last list.
//
// Paths: work_tree_path, git_directory_path and common_directory_path are resolved the way
// realpath() resolves them. Every relative path passed to or returned by src/git is relative to the
// work tree, has '/' between components and is in git's spelling (git_path_precompose).

enum struct GitResult : uint8_t {
    Ok,
    NotFound,            // no such ref or path
    ObjectMissing,       // the repository names this object but does not hold it: partial or shallow clone, or damage
    InSubmodule,         // the path leads into a submodule, whose files belong to another repository
    NotARepository,
    UnsupportedFormat,   // a valid repository in a format this reader does not implement
    Corrupt,             // data that does not follow its format
    TooLarge,            // larger than a size limit
    LimitExceeded,       // a table of this reader is full
    ArenaFull,           // the caller's arena cannot hold the result
    SystemError,         // a file could not be read
    Cancelled,
};

constexpr uint32_t GIT_SHA1_SIZE = 20;
constexpr uint32_t GIT_SHA256_SIZE = 32;

// SHA-1 object ids use the first 20 bytes; the rest is zero.
struct GitObjectId {
    uint8_t bytes[GIT_SHA256_SIZE];
};

bool git_object_id_equals(GitObjectId a, GitObjectId b);
bool git_object_id_is_zero(GitObjectId id);
// `digits` is exactly 2 * id_size hexadecimal digits of either case.
bool git_object_id_parse(String digits, uint32_t id_size, GitObjectId *id);
// Writes 2 * id_size lowercase hexadecimal digits to `digits`.
void git_object_id_format(GitObjectId id, uint32_t id_size, uint8_t *digits);

enum struct GitObjectKind : uint8_t {
    None,
    Commit,
    Tree,
    Blob,
    Tag,
};

constexpr uint32_t GIT_PACK_LIMIT = 4096;
constexpr uint32_t GIT_OPEN_PACK_LIMIT = 16;
constexpr uint32_t GIT_PACK_ID_FILTER_OBJECT_LIMIT = 32768;   // a pack with more objects has no id filter
constexpr uint64_t GIT_PACK_ID_FILTER_SIZE = 65536 / 8;
constexpr uint32_t GIT_OBJECT_DIRECTORY_LIMIT = 64;
constexpr uint32_t GIT_DELTA_CACHE_ENTRY_LIMIT = 256;
constexpr uint64_t GIT_DELTA_CACHE_SIZE = 32ull << 20;
constexpr uint64_t GIT_REPOSITORY_ARENA_SIZE = 64ull << 20;
constexpr uint64_t GIT_SCRATCH_SIZE = 4ull << 30;
constexpr uint64_t GIT_PACKED_REFS_SIZE_LIMIT = 64ull << 20;
constexpr uint32_t GIT_SYMBOLIC_REF_DEPTH_LIMIT = 5;

// One pack: its index file (version 2) and its data file. At most GIT_OPEN_PACK_LIMIT packs of a
// repository hold open descriptors; the one used longest ago is closed to open another. An open
// descriptor keeps a pack readable after `git gc` deleted it. An object id is looked up in the
// sorted ids of the index file with pread(): one read of a block in most cases, at most
// 3 + log2(objects of the pack); packs are tried in the order of their last hit.
//
// A pack that cannot hold an object is not tried, and so not opened, for it: the fan-out table
// tells for the first byte of an object id, and for a pack of at most
// GIT_PACK_ID_FILTER_OBJECT_LIMIT objects the id filter tells for the first two, one bit per value,
// set when an object of the pack starts with them. Both are read when the pack is opened and kept
// while it is closed. The filter costs one read of the whole index file, at most 2 MB, and its
// hashing, once for a file that keeps its size and modification time: it is taken only when the
// file's checksum holds, so that a damaged file hides no object once it is mended. Without the
// filter, a repository with more packs than may be open would open and close most of them for every
// object that is in none of the open ones, each loose object too.
//
// A slot never moves, so that indices into `packs` stay valid. When a listing no longer shows the
// index file of a pack, the pack is closed and its delta cache entries are dropped before the next
// lookup, and a later pack reuses the slot. A pack that a new listing still shows is closed as
// well, and so is every pack after a read that found damage: another file may have the name by now.
// When such a read began with a pack open or an entry in the delta cache, it is repeated once from
// the files that are there then, so that Corrupt is never the answer for what only an open file held.
struct GitPack {
    String name;                // file name without extension, "pack-<hash>"; in the repository arena
    uint32_t object_directory_index;
    int32_t index_descriptor;   // -1 while closed
    int32_t pack_descriptor;
    uint64_t index_size;
    int64_t index_modified_nanoseconds;   // of the index file when the pack was last opened
    uint64_t pack_size;
    uint32_t object_count;
    uint32_t fan_out[256];      // of the index file, read when the pack is first opened
    uint8_t *id_filter;         // GIT_PACK_ID_FILTER_SIZE bytes in the repository arena that stay with the slot, or nullptr
    uint64_t last_used;
    bool is_in_use;             // the slot holds a pack
    bool has_read_fan_out;
    bool has_id_filter;         // only with has_read_fan_out
};

// A recently reconstructed object that other objects are stored as differences against.
struct GitDeltaCacheEntry {
    uint32_t pack_index;
    uint64_t pack_offset;
    GitObjectKind kind;
    String content;   // in delta_cache_arena
};

struct GitRepository {
    Arena arena;                     // paths and tables that live as long as the repository is open
    String work_tree_path;           // absolute, without a trailing '/'
    String git_directory_path;       // holds HEAD and index (for a linked work tree: .git/worktrees/<name>)
    String common_directory_path;    // holds objects, refs, packed-refs, config
    String info_exclude_path;        // common_directory_path + "/info/exclude"
    String global_excludes_path;     // core.excludesFile, or its default; may name a file that does not exist
    uint32_t object_id_size;         // GIT_SHA1_SIZE or GIT_SHA256_SIZE
    bool is_case_insensitive;        // core.ignorecase
    bool is_precomposing_unicode;    // core.precomposeunicode
    bool is_partial_clone;           // a remote is marked promisor or extensions.partialClone is set: objects may be absent on purpose
    bool is_shallow;                 // common_directory_path/shallow exists
    bool is_sparse_checkout;         // core.sparseCheckout
    // core.symlinks is false, as git sets it on a volume without symbolic links: a symbolic link
    // of the git index is checked out as a file that holds the path the link leads to.
    bool has_links_as_files;
    // After UnsupportedFormat: which feature, in words fit for the status line ("reftable refs").
    String unsupported_reason;

    // "objects" of the repository first, then every directory reachable through objects/info/alternates.
    String object_directory_paths[GIT_OBJECT_DIRECTORY_LIMIT];
    // The modification time each pack directory had just before it was last listed. When an object
    // is found neither loose nor in a known pack, the pack directories are checked with stat(); if
    // a time differs they are listed again and the lookup is repeated once. A time that a file
    // system with a coarse clock may give to the next change as well is not kept (a whole number
    // of milliseconds, less than three seconds old): until such a directory has rested that long,
    // every object that is not found lists it again.
    int64_t pack_directory_modified_nanoseconds[GIT_OBJECT_DIRECTORY_LIMIT];
    uint32_t object_directory_count;

    Array<GitPack> packs;
    uint64_t pack_use_clock;
    uint32_t open_pack_count;

    // Dropped whole when the arena or the entries are used up.
    Arena delta_cache_arena;
    GitDeltaCacheEntry delta_cache[GIT_DELTA_CACHE_ENTRY_LIMIT];
    uint32_t delta_cache_entry_count;

    // The content of packed-refs, read again only when stat() shows that the file was replaced.
    Arena packed_refs_arena;
    String packed_refs;
    uint64_t packed_refs_fingerprint;

    Arena scratch;                   // working memory of one call; empty between calls
};

// Opens the repository whose work tree `path` (absolute; a file or directory that need not exist)
// lies in: the nearest directory at or above it that holds a ".git" directory, or a ".git" file of
// a linked work tree or submodule. A bare repository gives NotARepository.
//
// Format versions 0 and 1 are read. Extensions understood: objectFormat (sha1, sha256), refStorage
// (files only: reftable gives UnsupportedFormat), worktreeConfig, partialClone, preciousObjects,
// noop, relativeWorktrees, compatObjectFormat. Any other extension is ignored in version 0, as git
// does, and gives UnsupportedFormat in version 1 with its name in unsupported_reason.
//
// Configuration is read from $XDG_CONFIG_HOME/git/config (default ~/.config/git/config),
// ~/.gitconfig, common_directory_path/config and, with worktreeConfig, git_directory_path/
// config.worktree; later files win. include.path is followed to a depth of 10; includeIf and the
// system file are not read. Section and key names are compared ignoring ASCII case; a value that
// starts with "~/" is expanded. The default excludes file is $XDG_CONFIG_HOME/git/ignore, else
// ~/.config/git/ignore.
//
// git_repository_close is called after every open, also a failed one; unsupported_reason is valid
// until then.
//
// Worst case: a few stat() calls per directory above `path`, at most 256 configuration files of at
// most 16 MB each (LimitExceeded and TooLarge beyond), at most GIT_OBJECT_DIRECTORY_LIMIT alternates
// files of at most 1024 lines together, and one listing of the pack directory of each object
// directory (LimitExceeded beyond any of these, and beyond GIT_PACK_LIMIT packs).
GitResult git_repository_open(GitRepository *repository, String path);
void git_repository_close(GitRepository *repository);

// The work tree `path` belongs to: the nearest directory at or above it that holds a ".git"
// directory or file, resolved, in `arena`. Uses stat() only. NotARepository when there is none, or
// when `path` lies at or below a git directory. A document shows a diff only when this is the work
// tree of its project's repository: a file inside a submodule or a nested clone belongs elsewhere.
// A constant number of calls per directory above `path`.
GitResult git_work_tree_find(String path, Arena *arena, String *work_tree_path);

// The spelling git uses for a path or name read from disk (directory listing, resolved path, file
// panel, directory watch): `path` itself when it is ASCII, is not valid UTF-8 or the repository is
// not precomposing, else its precomposed form in `arena` (iconv from "UTF-8-MAC" to "UTF-8", which
// is what git does). False when `arena` is full. O(size of the path).
bool git_path_precompose(const GitRepository *repository, String path, Arena *arena, String *precomposed_path);

enum struct GitRefKind : uint8_t {
    LocalBranch,    // refs/heads/
    RemoteBranch,   // refs/remotes/, except the symbolic <remote>/HEAD
    Tag,            // refs/tags/
};

struct GitRef {
    String name;            // without the refs/<kind>/ prefix: "main", "origin/main", "v1.0"
    GitObjectId commit_id;  // annotated tags are followed to their commit
    GitRefKind kind;
};

constexpr uint32_t GIT_REF_LIMIT = 100000;

// Wherever refs are read: a loose ref file is read before packed-refs, which is the order in which
// a concurrent `git pack-refs` cannot hide a ref, and names ending in ".lock" are lock files and
// are left out. A packed-refs file with a line that does not follow the format, or without a
// newline at its end (a file that was cut off; git refuses it as well), gives Corrupt: from
// git_refs_list always, from git_ref_read and git_head_read when the ref has no file of its own.

// Every branch and tag that leads to a commit, ascending by kind and then by name, in `arena`.
// A ref that cannot be read or does not lead to a commit is left out. Stops at GIT_REF_LIMIT refs
// with LimitExceeded and a partial list; so it ends when refs/ holds more directory entries than it
// looks at or the repository's scratch cannot hold their names. Every ref of a partial list leads
// to the commit it leads to now. SystemError, and no list, when the listing of a directory below
// refs/ broke off with an error. Reads every ref and peels every tag: for the base picker, not for
// noticing changes. Worst case: packed-refs is read again (at most GIT_PACKED_REFS_SIZE_LIMIT), at
// most 4 * GIT_REF_LIMIT directory entries below refs/ are looked at, and for every ref its file
// and its object are read. Cancellation is checked before every directory entry and every ref;
// `control` may be null.
GitResult git_refs_list(GitRepository *repository, Arena *arena, GitRef **refs, uint32_t *ref_count, JobControl *control);

// The commit one ref leads to now. Symbolic refs are followed up to GIT_SYMBOLIC_REF_DEPTH_LIMIT
// links, annotated tags to their commit. A constant number of system calls, plus a search of the
// kept packed-refs, which is read again first when stat() shows that the file was replaced
// (O(its size) then), plus what git_object_peel_to_commit costs. NotFound when there is no such ref
// or it leads to a tree or a blob.
GitResult git_ref_read(GitRepository *repository, GitRefKind kind, String name, GitObjectId *commit_id);

struct GitHead {
    GitObjectId commit_id;   // zero when is_unborn; the object id HEAD or its branch holds, see git_head_read
    String branch_name;      // "main"; empty when is_detached
    bool is_detached;        // HEAD names a commit directly
    bool is_unborn;          // HEAD names a branch that has no commit yet
};

// What HEAD of the work tree names; branch_name is in `arena`. Costs what git_ref_read costs
// without the peeling: no object is read, so that asking again and again is cheap. commit_id is
// therefore not checked: git writes the id of a commit there, and when a repository holds another
// id, of an object that is absent or no commit, git_commit_read says so.
GitResult git_head_read(GitRepository *repository, Arena *arena, GitHead *head);

// A value that changes whenever the index file is replaced: device, inode, size and modification
// time of git_directory_path/index, hashed; 0 when there is none. One stat() call.
uint64_t git_index_fingerprint(const GitRepository *repository);
