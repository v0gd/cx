#pragma once

#include "base/base.h"
#include "base/memory.h"
#include "git/git_repository.h"

// The git index (git_directory_path + "/index"): for every tracked file its object id and the
// stat() values git saw when the file last matched that object. Comparing those values with a
// fresh stat() tells, without reading the file, that a file is unchanged.

struct GitIndexEntry {
    // Relative to the work tree, with '/' between components, none of which is empty, "." or ".."
    // (a sparse directory entry has one more '/' at its end). The byte behind it is zero, so that
    // path.data is a C string as well.
    String path;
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
constexpr uint64_t GIT_INDEX_FILE_SIZE_LIMIT = 2ull << 30;
constexpr uint64_t GIT_INDEX_ARENA_SIZE = 2ull << 30;

struct GitIndex {
    Arena arena;                     // the entries and their paths, reserved at exactly their size
    // Strictly ascending by path as unsigned bytes, then by stage. An entry of stage 0 shares its
    // path with no other entry.
    GitIndexEntry *entries;
    uint32_t entry_count;
    uint32_t version;
    // Both from fstat() of the descriptor the entries were read from, never from a second stat() of
    // the path. An entry whose file was modified at or after file_modified_nanoseconds cannot be
    // trusted by its stat() values alone. file_fingerprint is what git_index_fingerprint gives for
    // that file.
    int64_t file_modified_nanoseconds;
    uint64_t file_fingerprint;
};

// Reads index versions 2, 3 and 4 (version 4 compresses paths against their predecessor) into
// `index`, which is overwritten: destroy an earlier one first. After any result but Ok the index is
// zero-filled and holds no memory.
//
// The file is opened once and read whole through that descriptor into temporary memory, which is
// released before the function returns. Extensions are skipped. UnsupportedFormat for another
// version, for a split index (a "link" extension that names a shared index) and for an extension
// this reader does not know and git marks as required (a name that does not start with an uppercase
// letter; "sdir" of a sparse index is known). Corrupt for anything that does not follow the format:
// a wrong trailing checksum, unless the checksum is all zero (index.skipHash); a count, size or
// offset that leaves the file; a path that GitIndexEntry.path excludes, holds a zero byte or
// disagrees with the size stored for it; entries that are not in the order of GitIndex.entries;
// a path that ends in "/" without the mode GIT_MODE_DIRECTORY, or that mode without such a path
// or without the "sdir" extension that marks a sparse index; a file that ends before the size
// fstat() gave for it.
// LimitExceeded beyond GIT_INDEX_ENTRY_LIMIT entries. TooLarge when the file is larger than
// GIT_INDEX_FILE_SIZE_LIMIT, or its entries and paths need more than GIT_INDEX_ARENA_SIZE (paths of
// version 4 can expand to far more than the file holds). NotFound when the file does not exist,
// which is the state of a repository before its first `git add`, and for a path that cannot name a
// file: empty, of PATH_MAX bytes or more, with a zero byte, or through something that is not a
// directory. SystemError when it cannot be read or is not a regular file.
//
// All of this is decided before memory for the entries is taken: a file that is refused costs time
// in proportion to its size and the temporary memory for its bytes and, in version 4, for the longest
// of its paths, whatever counts and sizes it states.
//
// Cost: O(file size), in version 4 plus the size of the expanded paths; for a job. The bytes are read
// and hashed once and parsed twice (once to check them and to size the arena, once to fill it), and
// each path is compared with its predecessor. Measured on an M3 Max: 11 ms for 100 thousand entries
// (a file of 12 MB; 9 ms in version 4, 7 MB) and 0.5 s for 4 million entries (540 MB; 290 MB in
// version 4), nearly half of it for the checksum (a third in version 4); 50 ms to refuse a file of
// 270 MB that states 4 million entries without paths. Memory: the file while the function runs, and
// afterwards sizeof(GitIndexEntry) plus the path and one byte per entry: 15 MB for 100 thousand
// entries with paths of 56 bytes, 660 MB for 4 million.
GitResult git_index_read(GitIndex *index, String index_path, uint32_t object_id_size);
void git_index_destroy(GitIndex *index);

// The index of the entry with `path` and `stage` by binary search, or INVALID_INDEX.
uint32_t git_index_find(const GitIndex *index, String path, uint8_t stage);

// The value of GitIndex.file_fingerprint and of git_index_fingerprint for a file with these stat()
// values: hash_bytes over the four as uint64_t in this order, and 1 where that gives 0.
uint64_t git_index_file_fingerprint(uint64_t device, uint64_t inode, uint64_t size, int64_t modified_nanoseconds);
