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
constexpr uint64_t GIT_COMMIT_SIZE_LIMIT = 16ull << 20;   // of a commit and of an annotated tag
constexpr uint64_t GIT_TREE_SIZE_LIMIT = 256ull << 20;    // of one tree object
constexpr uint32_t GIT_TAG_CHAIN_LIMIT = 32;              // tags of tags

// The kind and size of an object without reconstructing its content: one small read per link of its
// delta chain, GIT_DELTA_CHAIN_LIMIT at most. The answer is not checked against `id`, so from a
// damaged repository it can be wrong where git_object_read yields Corrupt.
GitResult git_object_read_header(GitRepository *repository, GitObjectId id, GitObjectKind *kind, uint64_t *size);

// Reads a whole object into `arena`. TooLarge, before the content is inflated (its size is in the
// first bytes of the stream), for an object larger than `size_limit`, and as well when an object on
// its delta chain is larger than the greater of size_limit and GIT_DELTA_BASE_SIZE_LIMIT or does
// not fit into the repository's scratch. Delta chains are followed iteratively up to
// GIT_DELTA_CHAIN_LIMIT links (Corrupt beyond). The content is hashed and compared with `id`
// (Corrupt when they differ), so content that is returned is the object. Worst case O(chain length *
// largest object on the chain); cancellation is checked once per link. `control` may be null.
GitResult git_object_read(GitRepository *repository, GitObjectId id, uint64_t size_limit, Arena *arena, GitObjectKind *kind,
                          String *content, JobControl *control);

// Follows annotated tags until a commit is reached. NotFound when the chain ends at a tree or blob.
// Reads at most GIT_TAG_CHAIN_LIMIT tags (LimitExceeded beyond) and the commit, each whole and of at
// most GIT_COMMIT_SIZE_LIMIT (TooLarge beyond), so that the commit named is one the repository holds.
GitResult git_object_peel_to_commit(GitRepository *repository, GitObjectId id, GitObjectId *commit_id);

struct GitCommit {
    GitObjectId tree_id;
    GitObjectId *parent_ids;
    uint32_t parent_count;
    int64_t committer_time_seconds;
    String summary;   // first line of the message that is not blank, without the white space around it
};

// One object read; TooLarge beyond GIT_COMMIT_SIZE_LIMIT. O(size of the commit).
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
// directory "foo"). This is the order of the paths in GitIndex.entries. A tree whose entries are not
// in that order or repeat a name is Corrupt, here and wherever trees are read: every search relies
// on the order. So is a tree with a name that is empty, holds '/' or is "." or "..", or with a mode
// that is not 1 to 8 octal digits. Passed on as they are: a file and a directory of one name (in
// that order; git_tree_find_path finds the directory), a name git refuses to check out (".git"),
// and a mode git does not write. One object read; TooLarge beyond GIT_TREE_SIZE_LIMIT. O(size of
// the tree).
GitResult git_tree_read(GitRepository *repository, GitObjectId tree_id, Arena *arena, GitTreeEntry **entries,
                        uint32_t *entry_count);

// The entry at `path` below the tree `tree_id`. NotFound only when a tree that was read has no such
// entry, or a component that must be a directory is a file: the path is not in that commit. When
// such a component is a submodule the result is InSubmodule and `entry` is the submodule's entry.
// When the repository is_case_insensitive, a component without a byte-equal entry matches the one
// entry equal to it ignoring ASCII case; entry->name is the tree's spelling. One tree is read per
// component of `path`: O(sum of their sizes).
GitResult git_tree_find_path(GitRepository *repository, GitObjectId tree_id, String path, Arena *arena, GitTreeEntry *entry);

struct GitTreeFile {
    String path;     // relative to the root of the tree
    GitObjectId id;
    uint32_t mode;   // never GIT_MODE_DIRECTORY
};

constexpr uint32_t GIT_TREE_FILE_LIMIT = 4u << 20;

// Every file below the tree, ascending by path as unsigned bytes (the order of GitIndex.entries), in
// `arena`. Reads each tree object once: called once per base, not once per listing of changed
// files. LimitExceeded beyond GIT_TREE_FILE_LIMIT files, and beyond as many directories. The trees
// are held in the repository's scratch until the list is written (TooLarge when they do not fit):
// O(sum of their sizes). `control` may be null.
GitResult git_tree_list_files(GitRepository *repository, GitObjectId tree_id, Arena *arena, GitTreeFile **files,
                              uint32_t *file_count, JobControl *control);
// The index of `path` by binary search, or INVALID_INDEX.
uint32_t git_tree_files_find(const GitTreeFile *files, uint32_t file_count, String path);

// The common ancestor of two commits that the three-dot comparison of a pull request starts from.
// When there are several best common ancestors, the one with the latest committer time, which is
// what `git merge-base` prints; among equal times the one whose object id sorts first.
// NotFound when the histories share no commit; ObjectMissing instead when the walk met a shallow
// boundary or an absent commit before it found one. LimitExceeded after visiting `commit_limit`
// commits, of which those the repository does not hold count as well. Each commit is read once,
// and the walk takes at most 16 * (commit_limit + 1) steps of O(log(commit_limit) + parents of the
// commit) each: with more than four best common ancestors that can end it with LimitExceeded before
// `commit_limit` commits were visited. Memory: the repository's scratch, at most about 250 bytes
// per commit and 16 per parent (LimitExceeded when it is full; a million commits took 160 MB).
// Cancellation is checked at every step and before every parent; `control` may be null.
GitResult git_merge_base(GitRepository *repository, GitObjectId first_commit_id, GitObjectId second_commit_id,
                         uint32_t commit_limit, GitObjectId *merge_base_id, JobControl *control);

// True for the stand-in Git LFS stores in place of a file: at most 1024 bytes that start with
// "version https://git-lfs.github.com/spec/v1\n". The base of such a file is not in the repository;
// the editor says so instead of comparing with the stand-in.
bool git_blob_is_lfs_pointer(String content);
