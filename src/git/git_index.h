#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "git/git_repository.h"

// The git index (git_directory_path + "/index"): for every tracked file its object id and the
// stat() values git saw when the file last matched that object. Comparing those values with a
// fresh stat() tells, without reading the file, that a file is unchanged.

struct GitIndexEntry {
    String path;                     // relative to the work tree
    GitObjectId id;
    uint32_t mode;
    uint32_t size;                   // file size modulo 2^32
    uint32_t modified_seconds;
    uint32_t modified_nanoseconds;
    uint32_t changed_seconds;
    uint32_t changed_nanoseconds;
    uint32_t device;                 // low 32 bits
    uint32_t inode;                  // low 32 bits
    uint32_t user_id;
    uint32_t group_id;
    uint8_t stage;                   // 0 normally; 1 to 3 for the sides of an unresolved merge
    bool is_assumed_unchanged;       // the user told git not to check this file
    // Sparse checkout: absent from the work tree on purpose. Also set for a sparse directory entry,
    // which stands for a whole directory: its path ends in "/", its mode is GIT_MODE_DIRECTORY and
    // its id names a tree.
    bool is_skipped_in_work_tree;
    bool is_intent_to_add;           // registered with `git add -N`, content not yet staged
};

constexpr uint32_t GIT_INDEX_ENTRY_LIMIT = 4u << 20;
constexpr uint64_t GIT_INDEX_ARENA_SIZE = 2ull << 30;

struct GitIndex {
    Arena arena;
    GitIndexEntry *entries;          // ascending by path as unsigned bytes, then by stage
    uint32_t entry_count;
    uint32_t version;
    // Both from fstat() of the descriptor the entries were read from, never from a second stat() of
    // the path. An entry whose file was modified at or after file_modified_nanoseconds cannot be
    // trusted by its stat() values alone. file_fingerprint is what git_index_fingerprint gives for
    // that file.
    int64_t file_modified_nanoseconds;
    uint64_t file_fingerprint;
};

// Reads index versions 2, 3 and 4 (version 4 compresses paths against their predecessor).
// Extensions are skipped. UnsupportedFormat for a split index. Corrupt for anything that does not
// follow the format, including a wrong trailing checksum, unless the checksum is all zero
// (index.skipHash). LimitExceeded beyond GIT_INDEX_ENTRY_LIMIT entries. NotFound when the file does
// not exist, which is the state of a repository before its first `git add`.
GitResult git_index_read(GitIndex *index, String index_path, uint32_t object_id_size);
void git_index_destroy(GitIndex *index);
