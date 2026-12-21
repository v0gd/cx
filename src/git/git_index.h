#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "git/git_repository.h"

// The index file (.git/index): for every tracked file its object name and the stat() values git saw
// when the file last matched that object. Comparing those values with a fresh stat() tells, without
// reading the file, that a file is unchanged.

struct GitIndexEntry {
    String path;                     // relative to the work tree root
    GitObjectId id;
    uint32_t mode;
    uint32_t size;                   // file size modulo 2^32
    uint32_t modified_seconds;
    uint32_t modified_nanoseconds;
    uint32_t changed_seconds;
    uint32_t changed_nanoseconds;
    uint32_t device;
    uint32_t inode;
    uint32_t user_id;
    uint32_t group_id;
    uint8_t stage;                   // 0 normally; 1 to 3 for the sides of an unresolved merge
    bool is_assumed_unchanged;       // the user told git not to check this file
    bool is_skipped_in_work_tree;    // sparse checkout: absent from the work tree on purpose
    bool is_intent_to_add;           // registered with `git add -N`, content not yet staged
};

constexpr uint32_t GIT_INDEX_ENTRY_LIMIT = 4u << 20;

struct GitIndex {
    Arena arena;
    GitIndexEntry *entries;          // ascending by path as unsigned bytes, then by stage
    uint32_t entry_count;
    uint32_t version;
    // Modification time of the index file. An entry whose file was modified at or after it cannot
    // be trusted by its stat() values alone.
    int64_t file_modified_nanoseconds;
};

// Reads index versions 2, 3 and 4 (version 4 compresses paths against their predecessor).
// Extensions are skipped. A sparse-directory entry is returned with is_skipped_in_work_tree set.
// UnsupportedFormat for a split index. Corrupt for anything that does not follow the format,
// including a wrong trailing checksum, unless the checksum is all zero (index.skipHash).
// NotFound when the file does not exist, which is the state of a repository before its first `git add`.
GitResult git_index_read(String index_path, uint32_t object_id_size, GitIndex *index);
void git_index_destroy(GitIndex *index);
