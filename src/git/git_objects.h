#pragma once

#include <atomic>

#include "base/base.h"
#include "base/memory.h"
#include "git/git_repository.h"

// The object database: loose objects (zlib streams under objects/xx/) and packs (version 2 index,
// pack versions 2 and 3, offset and reference deltas). Every count, size and offset read from disk
// is checked against the bounds of its file before it is used; a damaged repository yields Corrupt.

enum struct GitObjectKind : uint8_t {
    Commit = 1,
    Tree = 2,
    Blob = 3,
    Tag = 4,
};

constexpr uint32_t GIT_DELTA_CHAIN_LIMIT = 4096;

// The kind and size of an object without reconstructing its content.
GitResult git_object_read_header(GitRepository *repository, GitObjectId id, GitObjectKind *kind, uint64_t *size);

// Reads a whole object into `arena`. An object larger than `size_limit` gives TooLarge before
// anything is inflated. Delta chains are followed iteratively up to GIT_DELTA_CHAIN_LIMIT links.
GitResult git_object_read(GitRepository *repository, GitObjectId id, uint64_t size_limit, Arena *arena, GitObjectKind *kind,
                          String *content);

// Follows annotated tags until a commit is reached. NotFound when the chain ends elsewhere.
GitResult git_object_peel_to_commit(GitRepository *repository, GitObjectId id, GitObjectId *commit_id);

struct GitCommit {
    GitObjectId tree_id;
    GitObjectId *parent_ids;
    uint32_t parent_count;
    int64_t committer_time_seconds;
    String summary;   // first line of the message
};

GitResult git_commit_read(GitRepository *repository, GitObjectId commit_id, Arena *arena, GitCommit *commit);

constexpr uint32_t GIT_MODE_DIRECTORY = 0040000;
constexpr uint32_t GIT_MODE_FILE = 0100644;
constexpr uint32_t GIT_MODE_EXECUTABLE = 0100755;
constexpr uint32_t GIT_MODE_SYMBOLIC_LINK = 0120000;
constexpr uint32_t GIT_MODE_SUBMODULE = 0160000;

struct GitTreeEntry {
    String name;
    GitObjectId id;
    uint32_t mode;
};

// The entries of one tree, in the order git stores them.
GitResult git_tree_read(GitRepository *repository, GitObjectId tree_id, Arena *arena, GitTreeEntry **entries,
                        uint32_t *entry_count);

// The entry at `path` below the tree `tree_id`; `path` is relative, with '/' between components.
// NotFound when any component is missing or a component that must be a directory is not one.
GitResult git_tree_find_path(GitRepository *repository, GitObjectId tree_id, String path, GitTreeEntry *entry);

// The common ancestor of two commits that the three-dot comparison of a pull request starts from.
// When there are several best ancestors, the one git would list first.
// NotFound when the histories share no commit. LimitExceeded after visiting `commit_limit` commits.
// Commits cut off by a shallow clone count as having no parents. `is_cancel_requested` may be null.
GitResult git_merge_base(GitRepository *repository, GitObjectId first_commit_id, GitObjectId second_commit_id,
                         uint32_t commit_limit, const std::atomic<bool> *is_cancel_requested, GitObjectId *merge_base_id);
