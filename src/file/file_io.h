#pragma once

#include <atomic>

#include "base/base.h"
#include "base/memory.h"
#include "text/document.h"

// Loading and saving files. Two promises hold on every path, including every failure:
//   - What was loaded never changes underneath the document, whatever happens to the file later.
//   - A path always holds either the complete old file or the complete new one, never a mixture
//     and never a truncated file.
// Every function here may block on I/O for as long as the file is large, so they are called from jobs.

enum struct FileResult : uint8_t {
    Ok,
    NotFound,
    AccessDenied,
    IsDirectory,
    NotRegularFile,   // device, socket, pipe...
    TooLarge,         // larger than the caller's limit
    NoSpace,
    IoError,
    ChangedOnDisk,    // the file is not the one that was loaded; nothing was written
    VerifyFailed,     // what was written does not read back as what was meant; the old file is intact
    Cancelled,
};

// What stat() said about a file when cx last read or wrote it. A later difference means someone
// else changed the file.
struct FileIdentity {
    uint64_t device;
    uint64_t inode;
    uint64_t size;
    int64_t modified_nanoseconds;
    uint32_t mode;
    bool exists;
};

FileIdentity file_identity(String path);
bool file_identity_equals(const FileIdentity *a, const FileIdentity *b);

enum struct TextEncoding : uint8_t {
    Utf8,
    Utf16LittleEndian,
    Utf16BigEndian,
};

enum struct LineEnding : uint8_t {
    Lf,
    CrLf,
};

// Progress of one load or save, shared between the job that works and the main loop that draws it.
struct FileProgress {
    std::atomic<uint64_t> done_size;
    std::atomic<uint64_t> total_size;
    std::atomic<bool> is_cancel_requested;
};

// Files up to this size are read into memory. Larger ones are mapped from a private snapshot:
// an APFS clone of the file (instant, shares storage with the file until either changes), or a
// full copy in the user's cache directory where cloning is impossible. The snapshot is unlinked as
// soon as it is mapped, so it disappears when the mapping does, even after a crash.
constexpr uint64_t FILE_HEAP_LOAD_SIZE_LIMIT = 64ull << 20;
constexpr uint64_t FILE_LINE_ENDING_SAMPLE_SIZE = 1ull << 20;

struct FileContent {
    // The document bytes as UTF-8, in write-protected memory, without the byte order mark.
    const uint8_t *data;
    uint64_t size;
    // What file_content_release needs.
    uint8_t *memory;
    uint64_t memory_size;
    bool is_mapped;

    FileIdentity identity;
    TextEncoding encoding;
    bool has_byte_order_mark;
    // The more frequent terminator in the first FILE_LINE_ENDING_SAMPLE_SIZE bytes; Lf when there is none.
    LineEnding line_ending;
    bool has_mixed_line_endings;
    // False when the bytes are not valid UTF-8. The document still holds them exactly, and they are
    // saved back exactly; they are only drawn as escapes.
    bool is_valid_utf8;
};

// Loads `path` (symbolic links are followed).
//
// Encoding: a UTF-8 byte order mark is removed and remembered. A file that starts with a UTF-16
// byte order mark, is at most FILE_HEAP_LOAD_SIZE_LIMIT bytes and converts to UTF-8 and back to the
// identical bytes is converted; any other file is taken as it is, byte for byte.
//
// `size_limit` bounds the file size (TooLarge beyond it). `progress` may be null.
FileResult file_load(String path, uint64_t size_limit, FileContent *content, FileProgress *progress);
void file_content_release(FileContent *content);

struct FileSaveRequest {
    String path;
    const DocumentSnapshot *snapshot;
    TextEncoding encoding;
    bool has_byte_order_mark;
    // The identity recorded when the file was loaded or last saved; exists == false for a file
    // that is expected not to exist yet.
    FileIdentity expected_identity;
    bool should_overwrite_changed_file;
};

// Writes the snapshot to request->path (symbolic links are followed: the link stays, its target is replaced).
//
//   1. Compares the file with expected_identity; on a difference returns ChangedOnDisk unless
//      should_overwrite_changed_file.
//   2. Writes everything to a new temporary file in the same directory and forces it to stable
//      storage (F_FULLFSYNC).
//   3. Reads the temporary file back and compares it with the snapshot: VerifyFailed on a difference.
//   4. Gives the temporary file the permissions, owner (where permitted), extended attributes and
//      access control list of the old file.
//   5. Renames it over the path, which is atomic, and forces the directory to stable storage.
//
// When the directory does not allow creating files, or the file has more than one hard link, step 5
// cannot be used without losing the file or its links. Then the new content is first written to
// and verified in a backup file in the user's cache directory, the file is rewritten in place and
// verified, and only then is the backup removed. If that rewrite fails halfway, the backup path is
// reported in `recovery_path` (room for PATH_MAX bytes, otherwise left empty).
//
// On any failure before step 5 the old file is untouched and the temporary file is removed.
// `saved_identity` receives the identity of the file as written. `progress` may be null.
FileResult file_save(const FileSaveRequest *request, FileIdentity *saved_identity, uint8_t *recovery_path,
                     FileProgress *progress);

// Small-file helpers for settings, themes and session state.
// Reads a whole file of at most `size_limit` bytes into `arena`.
FileResult file_read_all(String path, uint64_t size_limit, Arena *arena, String *content);
// Replaces `path` with `content` through a temporary file and an atomic rename; creates missing
// parent directories.
FileResult file_write_all(String path, String content);

enum struct DirectoryEntryKind : uint8_t {
    File,
    Directory,
    Other,
};

struct DirectoryEntry {
    String name;
    DirectoryEntryKind kind;   // of the link target when is_symbolic_link
    bool is_symbolic_link;
};

// Lists `path` without "." and "..", in no particular order; names are copied into `arena`.
// Stops after `entry_limit` entries and sets `is_truncated`.
FileResult directory_list(String path, uint32_t entry_limit, Arena *arena, DirectoryEntry **entries, uint32_t *entry_count,
                          bool *is_truncated);

// Absolute path with symbolic links, "." and ".." resolved, copied into `arena`. NotFound when it does not exist.
FileResult path_resolve(String path, Arena *arena, String *resolved_path);

// "~/.config/cx", "~/Library/Caches/cx" and the like, created on first use.
enum struct UserDirectory : uint8_t {
    Settings,   // settings and themes, edited by the user
    State,      // session state written by cx
    Cache,      // disposable: snapshots, save backups
};
String user_directory(UserDirectory directory, Arena *arena);
