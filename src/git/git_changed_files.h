#pragma once

#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"
#include "git/git_objects.h"
#include "git/git_repository.h"

// Lists the changed files of a work tree: files whose content on disk differs from the base, and
// untracked files that the ignore rules (git/git_ignore.h) do not exclude. The base is compared
// with the disk; the git index only says which paths are tracked and, through its stat() values,
// which files still hold the content of their index entry, so a run reads only files touched since
// git last looked. Runs in a job. Worst case O(base files + index entries + entries of the
// directories that are not ignored), plus reading at most hashed_size_limit bytes.
//
//  1. Tracked paths are examined through the index whatever the ignore rules say. The ignore rules
//     decide only for paths that are not in the index; ignored directories are not entered.
//  2. A file holds the content of its index entry, unread, when its size (modulo 2^32),
//     modification time and status change time equal the entry's (nanoseconds are compared only
//     when both are not zero) and it was modified before GitIndex.file_modified_nanoseconds.
//     Device, inode, user, group and the executable bit are not compared.
//  3. Any other file is read and hashed as a blob (a symbolic link: its target path). The result is
//     kept in hashed_files and reused by later runs while the stat() values of the file stay the
//     same, because cx never writes the index. It is kept only when the file was last modified at
//     least GIT_HASH_RACY_MARGIN_NANOSECONDS before it was read.
//  4. Content is compared byte for byte and, when that differs and the file contains "\r\n", once
//     more with "\r\n" read as "\n". Other conversions git may apply (LFS and other filters, ident,
//     working-tree-encoding) are not applied: such a file is Modified once it was touched.
//  5. is_assumed_unchanged: taken as its index entry without stat(). is_skipped_in_work_tree,
//     including sparse directory entries: not listed. is_intent_to_add: Added. stage != 0:
//     Conflicted.
//  6. A path that is in the base and on disk but not in the index is compared by content.
//  7. A submodule entry is compared by the object id in the index and never entered. A directory
//     that holds a ".git" entry is never entered; an entry named ".git" is never listed.
//  8. An untracked directory is listed file by file while it holds at most
//     GIT_UNTRACKED_DIRECTORY_FILE_LIMIT files that are not ignored, otherwise as one entry
//     (is_directory). A directory in which every file is ignored is not listed.
//  9. Names read from disk are converted with git_path_precompose. When the repository
//     is_case_insensitive, a directory entry that no index path equals byte for byte is still that
//     tracked file when lstat() of an index path gave the same inode.
// 10. Symbolic links are never followed; sockets, pipes and devices are not listed.

enum struct GitChangeKind : uint8_t {
    Added,        // in the index, not in the base
    Untracked,    // not in the index, not in the base, not ignored
    Modified,     // in the base; other content or another kind of entry on disk
    Removed,      // in the base; nothing on disk
    Conflicted,   // the index holds an unresolved merge for the path
};

struct GitChangedFile {
    String path;                // in the index's spelling; Untracked: as on disk, precomposed
    GitChangeKind kind;
    bool is_directory;          // Untracked only: a directory listed as a whole
    bool is_unverified;         // Modified only: stat() values differ but the content was not read (a limit was reached)
    uint32_t base_file_index;   // into the request's base_files; INVALID_INDEX when the path is not in the base
};

// The object id of a work tree file that a run had to read.
struct GitHashedFile {
    uint64_t path_hash;
    uint64_t size;
    uint64_t inode;
    int64_t modified_nanoseconds;
    int64_t changed_nanoseconds;
    GitObjectId id;
};

constexpr uint32_t GIT_CHANGED_FILE_LIMIT = 1u << 20;
constexpr uint32_t GIT_HASHED_FILE_LIMIT = 1u << 18;
constexpr uint32_t GIT_UNTRACKED_DIRECTORY_FILE_LIMIT = 256;
constexpr uint64_t GIT_HASH_RACY_MARGIN_NANOSECONDS = 2000000000;   // the coarsest file timestamp (FAT)
constexpr uint64_t GIT_CHANGED_FILES_ARENA_SIZE = 1ull << 30;

struct GitChangedFiles {
    Arena arena;                         // paths and items of the latest run
    GitChangedFile *items;               // ascending by path as unsigned bytes
    uint32_t count;
    bool is_truncated;                   // GIT_CHANGED_FILE_LIMIT reached
    // index.lock existed when the run began or ended: git was at work and the list may mix two states.
    bool has_seen_index_lock;
    uint64_t index_fingerprint;          // GitIndex.file_fingerprint of the index this run read
    // Survive from run to run. When hashed_files is full, the next run starts it empty.
    Array<GitHashedFile> hashed_files;
    HashIndex hashed_file_index;         // GitHashedFile.path_hash -> index in hashed_files
};

struct GitChangedFilesRequest {
    const GitTreeFile *base_files;       // from git_tree_list_files; count 0 when there is no base commit
    uint32_t base_file_count;
    String directory_path;               // only paths at or below this directory of the work tree; empty for all
    uint64_t hashed_file_size_limit;     // a larger file whose stat() values differ is Modified, is_unverified
    uint64_t hashed_size_limit;          // bytes one run may read in total; after that as above
};

// `changed_files` is zero-filled before the first run and passed again to every later run. A list
// is shown only when its index_fingerprint equals git_index_fingerprint(repository) after the run
// and has_seen_index_lock is false; otherwise the application keeps the previous list and runs
// again after the next change it is told of. `control` may be null.
GitResult git_changed_files_list(GitRepository *repository, const GitChangedFilesRequest *request, GitChangedFiles *changed_files,
                                 JobControl *control);
void git_changed_files_destroy(GitChangedFiles *changed_files);
