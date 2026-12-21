#pragma once

#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"
#include "git/git_repository.h"

// The object database: loose objects (zlib streams under objects/xx/) and packs (version 2 index,
// pack versions 2 and 3, offset and reference deltas). Every count, size and offset read from disk
// is checked against the bounds of its file before it is used; a damaged repository yields Corrupt.
// An object the repository does not hold yields ObjectMissing, from every function here.

constexpr uint32_t GIT_DELTA_CHAIN_LIMIT = 4096;
constexpr uint64_t GIT_DELTA_BASE_SIZE_LIMIT = 1ull << 30;

// The kind and size of an object without reconstructing its content.
GitResult git_object_read_header(GitRepository *repository, GitObjectId id, GitObjectKind *kind, uint64_t *size);

// Reads a whole object into `arena`. TooLarge, before the content is inflated (its size is in the
// first bytes of the stream), for an object larger than `size_limit`, and as well when an object on
// its delta chain is larger than the greater of size_limit and GIT_DELTA_BASE_SIZE_LIMIT or does
// not fit into the repository's scratch. Delta chains are followed iteratively up to
// GIT_DELTA_CHAIN_LIMIT links (Corrupt beyond). Worst case O(chain length * largest object on the
// chain); cancellation is checked once per link. `control` may be null.
GitResult git_object_read(GitRepository *repository, GitObjectId id, uint64_t size_limit, Arena *arena, GitObjectKind *kind,
                          String *content, JobControl *control);

// Follows annotated tags until a commit is reached. NotFound when the chain ends at a tree or blob.
GitResult git_object_peel_to_commit(GitRepository *repository, GitObjectId id, GitObjectId *commit_id);

struct GitCommit {
    GitObjectId tree_id;
    GitObjectId *parent_ids;
    uint32_t parent_count;
    int64_t committer_time_seconds;
    String summary;   // first line of the message
};

GitResult git_commit_read(GitRepository *repository, GitObjectId commit_id, Arena *arena, GitCommit *commit);

// Compare kinds through the mask: old trees hold 0100664 for a regular file.
constexpr uint32_t GIT_MODE_KIND_MASK = 0170000;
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

// The entries of one tree in the order git stores them: ascending by name as unsigned bytes, where
// the name of a directory compares as if it ended in "/" (the file "foo.c" comes before the
// directory "foo"). This is the order of the paths in GitIndex.entries.
GitResult git_tree_read(GitRepository *repository, GitObjectId tree_id, Arena *arena, GitTreeEntry **entries,
                        uint32_t *entry_count);

// The entry at `path` below the tree `tree_id`. NotFound only when a tree that was read has no such
// entry, or a component that must be a directory is a file: the path is not in that commit. When
// such a component is a submodule the result is InSubmodule and `entry` is the submodule's entry.
// When the repository is_case_insensitive, a component without a byte-equal entry matches the one
// entry equal to it ignoring ASCII case; entry->name is the tree's spelling.
GitResult git_tree_find_path(GitRepository *repository, GitObjectId tree_id, String path, Arena *arena, GitTreeEntry *entry);

struct GitTreeFile {
    String path;     // relative to the root of the tree
    GitObjectId id;
    uint32_t mode;   // never GIT_MODE_DIRECTORY
};

constexpr uint32_t GIT_TREE_FILE_LIMIT = 4u << 20;

// Every file below the tree, ascending by path as unsigned bytes (the order of GitIndex.entries), in
// `arena`. Reads each tree object once: called once per base, not once per listing of changed
// files. LimitExceeded beyond GIT_TREE_FILE_LIMIT files. `control` may be null.
GitResult git_tree_list_files(GitRepository *repository, GitObjectId tree_id, Arena *arena, GitTreeFile **files,
                              uint32_t *file_count, JobControl *control);
// The index of `path` by binary search, or INVALID_INDEX.
uint32_t git_tree_files_find(const GitTreeFile *files, uint32_t file_count, String path);

// The common ancestor of two commits that the three-dot comparison of a pull request starts from.
// When there are several best common ancestors, the one with the latest committer time, which is
// what `git merge-base` prints; among equal times the one whose object id sorts first.
// NotFound when the histories share no commit; ObjectMissing instead when the walk met a shallow
// boundary or an absent commit before it found one. LimitExceeded after visiting `commit_limit`
// commits. `control` may be null.
GitResult git_merge_base(GitRepository *repository, GitObjectId first_commit_id, GitObjectId second_commit_id,
                         uint32_t commit_limit, GitObjectId *merge_base_id, JobControl *control);

// True for the stand-in Git LFS stores in place of a file: at most 1024 bytes that start with
// "version https://git-lfs.github.com/spec/v1\n". The base of such a file is not in the repository;
// the editor says so instead of comparing with the stand-in.
bool git_blob_is_lfs_pointer(String content);
