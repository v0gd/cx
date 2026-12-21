#pragma once

#include <atomic>

#include "base/base.h"
#include "base/memory.h"
#include "git/git_repository.h"

// File access for the readers in src/git; private to the module. The system calls made here are
// counted, so that a test can state how many a call costs. The object reader (repository, refs,
// packs, objects) makes every system call through these functions. git_changed_files.cpp makes the
// calls that are relative to a directory descriptor or must not follow a symbolic link itself and
// counts them in git_system_call_count as well; git_index.cpp and git_ignore.cpp read their files
// themselves and are not counted. Descriptors are opened read-only, close-on-exec and non-blocking,
// so that a pipe or device placed where a file is expected cannot stop the reader.

extern std::atomic<uint64_t> git_system_call_count;   // a directory listing counts as its open and its close
extern std::atomic<uint64_t> git_pread_call_count;    // the part of git_system_call_count that is pread()

constexpr uint64_t GIT_PATH_SIZE_LIMIT = 4096;

// A path put together for one system call. Text that does not fit, or that holds a zero byte, makes
// the path invalid; an invalid path is answered like the path of a file that does not exist.
struct GitPathBuffer {
    uint8_t bytes[GIT_PATH_SIZE_LIMIT];   // followed by a zero byte at bytes[size]
    uint64_t size;
    bool is_invalid;
};

void git_path_buffer_set(GitPathBuffer *path, String text);
void git_path_buffer_append(GitPathBuffer *path, String text);
// Appends `name` after a '/' unless the path is empty or ends in one.
void git_path_buffer_append_component(GitPathBuffer *path, String name);
String git_path_buffer_string(const GitPathBuffer *path);

struct GitFileStatus {
    uint64_t device;
    uint64_t inode;
    uint64_t size;
    int64_t modified_nanoseconds;
    bool is_regular_file;
    bool is_directory;
};

// A value that changes whenever a file is replaced: its device, inode, size and modification time,
// hashed. Never 0.
uint64_t git_file_status_fingerprint(const GitFileStatus *status);
// True when a change that follows may leave a modification time as it is: the time is a whole
// number of milliseconds, as the coarse clocks of some file systems give it (steps of two seconds
// on FAT, of one on HFS+), and is less than three seconds old. Whoever keeps such a time to notice
// the next change must look again instead.
bool git_file_time_is_racy(int64_t modified_nanoseconds);

// The results of the functions below: Ok; NotFound when nothing is at the path, a component of it
// is not a directory, or the path is invalid; SystemError for every other failure.

// stat(): symbolic links are followed.
GitResult git_file_read_status(const GitPathBuffer *path, GitFileStatus *status);
GitResult git_file_open(const GitPathBuffer *path, int32_t *descriptor);
void git_file_close(int32_t descriptor);
// fstat().
GitResult git_file_read_descriptor_status(int32_t descriptor, GitFileStatus *status);
// Reads `size` bytes at `offset`. *read_size is smaller only when the file ends before that.
GitResult git_file_read_at(int32_t descriptor, uint64_t offset, uint8_t *buffer, uint64_t size, uint64_t *read_size);

// Reads a whole regular file into `arena` with open, fstat, read and close. TooLarge beyond
// `size_limit` bytes, ArenaFull when the arena cannot hold it, Corrupt when it is not a regular
// file. `status`, when not null, is what fstat() said before the first byte was read.
GitResult git_file_read_all(const GitPathBuffer *path, uint64_t size_limit, Arena *arena, String *content,
                            GitFileStatus *status);

// Reads the first line of a file, without its "\n", into `buffer` with three system calls: open,
// read, close (one read more when the file does not end in "\n"). TooLarge when the line does not
// fit. When the path names a symbolic link and `should_follow_symbolic_link` is false, the link is
// not followed: `*is_symbolic_link` is set and the line is the text of the link (two system calls).
GitResult git_file_read_first_line(const GitPathBuffer *path, bool should_follow_symbolic_link, uint8_t *buffer,
                                   uint64_t capacity, uint64_t *size, bool *is_symbolic_link);

// The path as realpath() resolves it. NotFound when it does not exist.
GitResult git_path_resolve(String path, GitPathBuffer *resolved_path);

enum struct GitDirectoryEntryKind : uint8_t {
    File,
    Directory,
    Other,   // also when the file system does not tell: the caller asks with git_file_read_status
};

struct GitDirectoryEntry {
    String name;   // valid until the next call for the same directory
    GitDirectoryEntryKind kind;
};

struct GitDirectory {
    void *handle;
};

GitResult git_directory_open(GitDirectory *directory, const GitPathBuffer *path);
// The next entry, with `*has_entry` set; at the end of the listing Ok without an entry. SystemError
// when the directory could not be read to its end: the entries read so far are not all it holds.
// "." and ".." are not listed.
GitResult git_directory_read_next(GitDirectory *directory, GitDirectoryEntry *entry, bool *has_entry);
void git_directory_close(GitDirectory *directory);

// The value of an environment variable; empty when it is not set.
String git_environment_read(const char *name);
