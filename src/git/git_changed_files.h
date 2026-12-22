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
// git last looked. Runs in a job. Worst case O(n log n) for n = base files + index entries +
// entries of the directories that are not ignored (each directory's names are sorted), plus
// reading at most hashed_size_limit bytes. A run makes at most one lstat() per tracked path and
// one directory listing per directory it enters; a file that must be read costs five calls more
// (open, fstat, one pread per 256 KB, fstat, close), and its preads twice when rule 4 compares it a
// second time. One lstat() more is made for a path below a directory that the index or the base
// spell in several ways (rule 9), and for every entry of a directory on a file system that does
// not tell the kinds of its entries. Reading the index (git/git_index.h) and the .gitignore of
// every directory entered (git/git_ignore.h) comes on top and is not in git_system_call_count.
//
//  1. Tracked paths are examined through the index whatever the ignore rules say. The ignore rules
//     decide only for paths that are not in the index; ignored directories are entered only for
//     the tracked paths below them.
//  2. A file holds the content of its index entry, unread, when its size (modulo 2^32),
//     modification time and status change time equal the entry's (nanoseconds are compared only
//     when both are not zero) and it was modified before GitIndex.file_modified_nanoseconds; where
//     the nanoseconds of the modification time were not compared, in a second before that of the
//     index, as git has it: whole seconds cannot tell a change after git looked from one before.
//     Device, inode, user, group and the executable bit are not compared. An entry of size 0 whose
//     object id is not the empty blob's never matches: git marks an entry so whose file it could
//     not tell from one changed in the moment the index was written.
//  3. Any other file is read and hashed as a blob (a symbolic link: its target path). The result is
//     kept in hashed_files and reused by later runs while the stat() values of the file stay the
//     same, because cx never writes the index. It is kept only when the file was last modified at
//     least GIT_HASH_RACY_MARGIN_NANOSECONDS before it was read.
//  4. Content is compared byte for byte and, when that differs and the file contains "\r\n", once
//     more with "\r\n" read as "\n". A file that holds the content of its index entry is compared
//     through the entry's object id alone, so that it is listed alike read and unread. Other
//     conversions git may apply (LFS and other filters, ident, working-tree-encoding) are not
//     applied: such a file is Modified once it was touched.
//  5. is_assumed_unchanged and is_skipped_in_work_tree: taken as its index entry without stat(),
//     as git takes both; in a sparse checkout (GitRepository.is_sparse_checkout) a skipped file that
//     its directory lists all the same is examined like any other, as git examines it. A sparse
//     directory entry is not listed and not entered: what differs from the base below it, and what
//     is untracked there, is missing from the list. is_intent_to_add: Added, or compared by
//     content when the base holds the path. stage != 0: Conflicted, one item per path.
//  6. A path that is in the base and on disk but not in the index is compared by content, whatever
//     the ignore rules say.
//  7. A submodule entry is compared by the object id in the index and never entered: paths that
//     the base holds below it are Removed. A directory that holds a ".git" entry is never entered:
//     when a tracked path lies below it, nothing below it is listed; otherwise it is one Untracked
//     item (is_directory) unless it is ignored or the index holds a submodule entry for it. An
//     entry named ".git" is never listed, and a tracked path with a component "", ".", "..",
//     ".git" (in any case) or one that holds a zero byte is not examined.
//  8. An untracked directory is listed file by file while it holds at most
//     GIT_UNTRACKED_DIRECTORY_FILE_LIMIT items that are not ignored, otherwise as one item
//     (is_directory). A directory in which every file is ignored is not listed.
//  9. Names read from disk are converted with git_path_precompose. A tracked path is looked for
//     under the name the index gives it: among the names of its directory, then by lstat(), which
//     finds it under any name the file system takes for the same. When the repository
//     is_case_insensitive, the directory entry with the inode lstat() gave is then that tracked
//     path and not an untracked one when its name differs from the tracked one only in the case of
//     ASCII letters, or both names hold bytes beyond ASCII (among hard links, the first such
//     entry); a path that rule 5 keeps from being examined claims its entry alike. Where the index
//     and the base spell one directory in several ways, the paths of every spelling are examined,
//     and what is untracked in the directory is listed once: below the spelling the disk has, else
//     below the first that reaches it. Untracked paths below a tracked directory carry the
//     directory's name as the index spells it; the ignore rules are matched with the names read
//     from disk, as git matches them.
// 10. Symbolic links are never followed; sockets, pipes and devices are not listed, except as the
//     Modified state of a path the base holds.
// 11. With core.symlinks false (GitRepository.has_links_as_files) a file at the path of an index
//     entry that is a symbolic link stands for that link, as git takes it: its content is compared
//     as the path the link holds.
// 12. A file that was moved or copied is not paired with the path it came from: the old path is
//     Removed and the new one Added or Untracked, as git lists them with --no-renames.
//
// Added and Removed describe the disk: a path of the index that the base does not hold is Added
// only when a file or symbolic link is on disk (a submodule entry: when anything is), and a path of
// the base with a directory, socket, pipe or device in its place is Modified.
//
// The work tree is opened once and every directory is opened below that descriptor by its path in
// the work tree, so a work tree that is moved during a run is walked to its end as the directory it
// was. A directory whose path below the work tree is longer than one system call takes (PATH_MAX),
// or leads through a symbolic link by the time it is opened, is taken as absent: the tracked paths
// below it are Removed and nothing untracked below it is listed. git does not reach it either.

enum struct GitChangeKind : uint8_t {
    Added,        // in the index, not in the base
    Untracked,    // not in the index, not in the base, not ignored
    Modified,     // in the base; other content or another kind of entry on disk
    Removed,      // in the base; nothing on disk
    Conflicted,   // the index holds an unresolved merge for the path
};

struct GitChangedFile {
    String path;                // in the index's spelling; Untracked: as on disk, precomposed; a zero byte follows it
    GitChangeKind kind;
    bool is_directory;          // Untracked only: a directory listed as a whole; its path ends in "/"
    // Modified only: stat() values differ but the content was not read: a limit was reached, or the
    // file could not be examined (lstat() failed) or read, or was written while it was read.
    bool is_unverified;
    uint32_t base_file_index;   // into the request's base_files; INVALID_INDEX when the path is not in the base
};

// The object id of a work tree file that a run had to read. Paths with one path_hash share an
// entry, which is that of the file read last; the stat() values tell whose it is.
struct GitHashedFile {
    uint64_t path_hash;         // hash_bytes of the path
    uint64_t size;
    uint64_t inode;
    int64_t modified_nanoseconds;
    int64_t changed_nanoseconds;
    GitObjectId id;
    GitObjectId converted_id;   // of the content with "\r\n" read as "\n"; zero when the content holds no "\r\n"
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
    bool is_truncated;                   // GIT_CHANGED_FILE_LIMIT reached or the arena full: the list ends early
    // index.lock existed when the run began or ended: git was at work and the list may mix two states.
    bool has_seen_index_lock;
    uint64_t index_fingerprint;          // GitIndex.file_fingerprint of the index this run read
    uint64_t hashed_size;                // bytes of files and symbolic links this run read
    // Survive from run to run. When hashed_files is full, the next run starts it empty.
    Array<GitHashedFile> hashed_files;
    HashIndex hashed_file_index;         // GitHashedFile.path_hash -> index in hashed_files
};

struct GitChangedFilesRequest {
    const GitTreeFile *base_files;       // from git_tree_list_files; count 0 when there is no base commit
    uint32_t base_file_count;
    // Only paths at or below this path of the work tree; empty for all. Components are separated
    // by one "/" and none is "", "." or ".."; a tracked path is given as the index spells it. The
    // directories above it are listed but not examined, and rule 8 counts from this path down: an
    // untracked directory above it is not listed as a whole.
    String directory_path;
    uint64_t hashed_file_size_limit;     // a larger file whose stat() values differ is Modified, is_unverified
    uint64_t hashed_size_limit;          // bytes one run may read in total; after that as above
};

// `changed_files` is zero-filled before the first run and passed again to every later run. A list
// is shown only when its index_fingerprint equals git_index_fingerprint(repository) after the run
// and has_seen_index_lock is false; otherwise the application keeps the previous list and runs
// again after the next change it is told of. `base_files` ascend by path. `control` may be null;
// its sizes count index entries and base files. Cancellation is looked for in every directory,
// every 256 entries of a directory and before every 256 KB read from a file; sorting the names of
// one directory is one step (a directory of 100 thousand entries is read and sorted in 50 ms, and
// a run in it ends within 12 ms of its cancellation; with names of 255 bytes, in 170 ms and 32 ms).
// Uses the repository's scratch. Any result but Ok leaves an empty list and keeps hashed_files:
// NotFound for a directory_path that is not as described; what git_index_read returns for an index
// that cannot be read (a missing index is an empty one); SystemError when the work tree or a
// directory with tracked paths cannot be listed, the listing of any directory breaks off with an
// error, or the directory that was walked is no longer the one at the path of the work tree when
// the run ends (an untracked directory that cannot be opened lists nothing);
// TooLarge when the scratch cannot hold the entries of the directories on one path; Cancelled.
GitResult git_changed_files_list(GitRepository *repository, const GitChangedFilesRequest *request,
                                 GitChangedFiles *changed_files, JobControl *control);
void git_changed_files_destroy(GitChangedFiles *changed_files);
