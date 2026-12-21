#pragma once

#include "base/base.h"
#include "base/memory.h"

// Read-only access to a git repository on disk. Nothing in src/git writes inside a .git directory,
// creates a lock file or runs the git program, so it can never interfere with git commands the user
// runs. Files it reads may be replaced by git at any moment; every reader copes with a file that
// vanished or changed by reporting NotFound or Corrupt, never by crashing.
//
// A GitRepository is used by one thread at a time.

enum struct GitResult : uint8_t {
    Ok,
    NotFound,            // no such repository entry: object, ref or path
    NotARepository,
    UnsupportedFormat,   // a valid repository in a format this reader does not implement
    Corrupt,             // data that does not follow its format
    TooLarge,            // larger than the caller's size limit
    LimitExceeded,       // a table of this reader is full
    IoError,
    Cancelled,
};

constexpr uint32_t GIT_SHA1_SIZE = 20;
constexpr uint32_t GIT_SHA256_SIZE = 32;

// An object name. SHA-1 names use the first 20 bytes; the rest is zero.
struct GitObjectId {
    uint8_t bytes[GIT_SHA256_SIZE];
};

bool git_object_id_equals(GitObjectId a, GitObjectId b);
bool git_object_id_is_zero(GitObjectId id);
// `hex` is exactly 2 * id_size hexadecimal digits of either case.
bool git_object_id_parse(String hex, uint32_t id_size, GitObjectId *id);
// Writes 2 * id_size lowercase hexadecimal digits to `hex`.
void git_object_id_format(GitObjectId id, uint32_t id_size, uint8_t *hex);

// One pack: its index and data files, mapped read-only. A mapping survives the file being deleted
// by `git gc`, so objects found in it stay readable.
struct GitPack {
    String name;                // file name without extension, "pack-<hash>"
    const uint8_t *index_data;
    uint64_t index_size;
    const uint8_t *pack_data;
    uint64_t pack_size;
    uint32_t object_count;
};

constexpr uint32_t GIT_PACK_LIMIT = 4096;
constexpr uint64_t GIT_PACK_RESCAN_INTERVAL_NANOSECONDS = 1000000000;
constexpr uint32_t GIT_OBJECT_DIRECTORY_LIMIT = 64;
constexpr uint32_t GIT_DELTA_CACHE_ENTRY_LIMIT = 256;
constexpr uint64_t GIT_DELTA_CACHE_SIZE_LIMIT = 64ull << 20;

// A recently reconstructed object that other objects are stored as differences against.
struct GitDeltaCacheEntry {
    uint32_t pack_index;
    uint64_t pack_offset;
    uint8_t kind;
    uint8_t *content;
    uint64_t content_size;
    uint64_t last_used;
};

struct GitRepository {
    Arena arena;                     // paths and tables that live as long as the repository is open
    String work_tree_path;           // absolute, without a trailing '/'; empty for a bare repository
    String git_directory_path;       // holds HEAD and index (for a linked work tree: .git/worktrees/<name>)
    String common_directory_path;    // holds objects, refs, packed-refs, config
    String info_exclude_path;        // common_directory_path + "/info/exclude"
    String global_excludes_path;     // core.excludesFile, or its default; may name a file that does not exist
    uint32_t object_id_size;         // GIT_SHA1_SIZE or GIT_SHA256_SIZE
    // After UnsupportedFormat: which feature, in words fit for a status line ("reftable refs").
    String unsupported_reason;

    // "objects" of the repository first, then every directory reachable through objects/info/alternates.
    String object_directory_paths[GIT_OBJECT_DIRECTORY_LIMIT];
    uint32_t object_directory_count;

    Array<GitPack> packs;
    // Pack directories are listed again when an object is missing, at most once per
    // GIT_PACK_RESCAN_INTERVAL_NANOSECONDS.
    uint64_t packs_listed_at_nanoseconds;

    GitDeltaCacheEntry delta_cache[GIT_DELTA_CACHE_ENTRY_LIMIT];
    uint64_t delta_cache_size;
    uint64_t delta_cache_clock;
    Arena scratch;                   // working memory of one call; empty between calls
};

// Finds the repository that `path` (a file or directory, which need not exist) belongs to by
// walking up to the nearest ".git" directory or ".git" file of a linked work tree or submodule.
// UnsupportedFormat for reftable refs, and for repository format versions and extensions this
// reader does not know; SHA-256 repositories are supported.
GitResult git_repository_open(GitRepository *repository, String path);
void git_repository_close(GitRepository *repository);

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

// Every branch and tag that leads to a commit, ascending by kind and then by name, in `arena`.
// Loose ref files take precedence over packed-refs. A ref that cannot be read or does not lead to a
// commit is left out. Stops at GIT_REF_LIMIT refs with LimitExceeded and a valid partial list.
GitResult git_refs_list(GitRepository *repository, Arena *arena, GitRef **refs, uint32_t *ref_count);

struct GitHead {
    GitObjectId commit_id;   // zero when is_unborn
    String branch_name;      // "main"; empty when is_detached
    bool is_detached;        // HEAD names a commit directly
    bool is_unborn;          // HEAD names a branch that has no commit yet
};

GitResult git_head_read(GitRepository *repository, Arena *arena, GitHead *head);

// A value that changes whenever HEAD, any ref or the index changes; derived from stat() of the
// files and directories involved, so it costs a few system calls and reads no file content.
// How the application notices commits, checkouts, fetches and staging done outside the editor.
uint64_t git_repository_fingerprint(GitRepository *repository);
