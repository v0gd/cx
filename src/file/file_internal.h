#pragma once

#include <limits.h>
#include <sys/stat.h>

#include "base/base.h"
#include "base/job_control.h"
#include "file/file.h"
#include "text/document.h"

// What the source files of src/file share with each other. Nothing outside src/file includes this.

// The most bytes one read or write call moves, and the size of the buffers they move through.
// The cancel request is looked at between two such calls.
constexpr uint64_t FILE_TRANSFER_SIZE = 1ull << 20;

FileResult file_result_from_errno(int32_t error);
FileIdentity file_identity_from_status(const struct stat *status);

// Copies `path` and a terminating zero to `c_string` (PATH_MAX bytes). False when the path is
// empty, does not fit or contains a zero byte: no such path names a file.
bool file_path_to_c_string(String path, char *c_string);

// The operations one file_save or file_write_all call has made so far, counted for file_fault.
struct FileOperations {
    uint64_t count;
};

// Counts one operation. True when file_fault makes it fail: errno is EIO or ENOTSUP then and the
// system call must not be made. Does not return when file_fault ends the process. `operations` may be null
// wherever nothing is counted, and so it may in every file_operation_ function.
bool file_operation_is_failing(FileOperations *operations);

// Each file_operation_ function is one operation: one system call, repeated while a signal
// interrupts it, that returns what the system call returns and leaves its error in errno.
// Descriptors are opened with O_CLOEXEC; names are looked up relative to `directory_descriptor`.
int32_t file_operation_open(FileOperations *operations, int32_t directory_descriptor, const char *name, int32_t flags,
                            uint32_t mode);
int32_t file_operation_read_status(FileOperations *operations, int32_t descriptor, struct stat *status);
// Of the name itself, also when it is a symbolic link.
int32_t file_operation_read_status_at(FileOperations *operations, int32_t directory_descriptor, const char *name,
                                      struct stat *status);
// Reads until `size` bytes are read or the file ends; returns the number of bytes read, or -1.
// A read that answers EAGAIN is repeated once file_descriptor_set_blocking has cleared the flag.
int64_t file_operation_read(FileOperations *operations, int32_t descriptor, uint8_t *bytes, uint64_t size, uint64_t offset);
// Writes all `size` bytes or returns -1.
int32_t file_operation_write(FileOperations *operations, int32_t descriptor, const uint8_t *bytes, uint64_t size,
                             uint64_t offset);
// Reserves room for a file that will be `size` bytes long, so that a volume that is too full says
// so (ENOSPC) before the first byte is written.
int32_t file_operation_reserve(FileOperations *operations, int32_t descriptor, uint64_t size);
// F_FULLFSYNC; a second operation, fsync(), where the file system answers ENOTSUP, ENOTTY or EINVAL.
int32_t file_operation_sync(FileOperations *operations, int32_t descriptor);
// file_operation_sync of a directory by the rule of file.h: 0 also when the file system does not
// support it for a directory. Every sync of a directory goes through here.
int32_t file_operation_sync_directory(FileOperations *operations, int32_t descriptor);
// `flags` are those of renamex_np; 0 is a plain rename.
int32_t file_operation_rename(FileOperations *operations, int32_t directory_descriptor, const char *from_name,
                              const char *to_name, uint32_t flags);
int32_t file_operation_unlink(FileOperations *operations, int32_t directory_descriptor, const char *name);

// Closing is not an operation: nothing depends on its result. Does nothing for a negative descriptor.
void file_descriptor_close(int32_t descriptor);
// Clears O_NONBLOCK, which a file is opened with only so that a pipe or a device cannot stall the
// open. Every such descriptor comes here once fstat() has shown a regular file: content that is
// not on the disk yet (a file that a cloud provider downloads on demand) is waited for, where the
// flag would make a read fail with EAGAIN. The one exception is the descriptor that only takes the
// lock of a recovery file and is never read. Not an operation. True when the flag was set and is
// cleared now.
bool file_descriptor_set_blocking(int32_t descriptor);

// Opens the directory `path` (relative to `directory_descriptor` unless absolute; it is changed and
// restored while the call runs), making every directory on the way that is missing with `mode` and
// forcing the parent of each one made to stable storage. Returns the descriptor, or -1 with errno.
// The descriptor is open for searching (O_SEARCH): names can be looked up below it and it can be
// forced to stable storage, but its entries cannot be read.
int32_t file_operation_open_directory(FileOperations *operations, int32_t directory_descriptor, char *path, uint32_t mode);

// Writes the path of a user directory as user_directory_path returns it, followed by "/" and `name`
// unless `name` is empty, with a terminating zero to `path` (PATH_MAX bytes). False when the home
// directory is unknown, a relative directory cannot be resolved or the path does not fit.
bool file_user_directory_format(UserDirectory directory, String name, char *path);

// The bytes a snapshot is saved as: the byte order mark, if any, and the text in `encoding`.
struct EncodedText {
    const DocumentSnapshot *snapshot;
    FileEncoding encoding;
    bool has_byte_order_mark;
    uint64_t size;
};

struct EncodedTextCursor {
    uint64_t piece_index;
    uint64_t piece_offset;
    bool has_passed_byte_order_mark;
};

// Fills in `text`. Returns Ok, NotEncodable (UTF-16 from text that is not valid UTF-8), Cancelled,
// or VerifyFailed when the pieces of the snapshot do not add up to its size.
// O(pieces) for UTF-8 and O(snapshot size) for UTF-16.
FileResult encoded_text_measure(EncodedText *text, const DocumentSnapshot *snapshot, FileEncoding encoding,
                                bool has_byte_order_mark, JobControl *control);
// The bytes of `text` that follow the ones returned so far, at least one and at most
// FILE_TRANSFER_SIZE of them; empty at the end. They lie in `buffer` (FILE_TRANSFER_SIZE bytes) or
// in a store of the snapshot and are valid until the next call with the same buffer.
// `text` has been measured with the result Ok.
String encoded_text_next(const EncodedText *text, EncodedTextCursor *cursor, uint8_t *buffer);

// A snapshot of one piece that holds `bytes`; `piece` is its storage.
DocumentSnapshot document_snapshot_from_bytes(String bytes, Piece *piece);

// What file_text_decode knows about the bytes of a file before it converts any of them.
struct FileTextFormat {
    FileEncoding encoding;       // a UTF-16 encoding only when the bytes are UTF-16 that converts
    bool has_byte_order_mark;    // a mark that is not part of the text: UTF-8, or UTF-16 that converts
    bool is_unconverted;
    uint64_t converted_size;     // the size of the UTF-8 text when the encoding is UTF-16
};

// The three steps of file_text_decode, which file_load takes one by one because it keeps converted
// text in memory of its own. Each returns Ok or Cancelled.
FileResult file_text_detect(String file_bytes, FileTextFormat *format, JobControl *control);
// Converts UTF-16 to UTF-8 in `converted` (format->converted_size bytes). `is_identical` tells
// whether the UTF-8 encodes back to exactly `file_bytes`; when it does not, the file is kept byte
// for byte after all.
FileResult file_text_convert(String file_bytes, const FileTextFormat *format, uint8_t *converted, JobControl *control,
                             bool *is_identical);
// Sets bytes, encoding, has_byte_order_mark and is_unconverted of `text` for bytes that are not converted.
void file_text_keep(FileText *text, String file_bytes, const FileTextFormat *format);
// Fills in what is found by reading text->bytes: the line terminator and whether the bytes are
// valid UTF-8.
FileResult file_text_scan(FileText *text, JobControl *control);

// Writes `text` to `descriptor` from offset 0, and reads it back and compares (VerifyFailed on a
// difference, also when the file goes on behind the text). Both add the bytes they move to
// control's done_size and return Cancelled only when `is_cancellable`.
FileResult encoded_text_write(FileOperations *operations, const EncodedText *text, int32_t descriptor, uint8_t *buffer,
                              JobControl *control, bool is_cancellable);
FileResult encoded_text_verify(FileOperations *operations, const EncodedText *text, int32_t descriptor, uint8_t *buffer,
                               uint8_t *read_buffer, JobControl *control, bool is_cancellable);

// The recovery files of one in-place rewrite, in "<UserDirectory::State>/recovery". <id> is 16
// hexadecimal digits. "<id>.content" is made first and holds an exclusive lock (flock) for as long
// as its rewrite runs, so that a recovery nobody holds locked belongs to a rewrite that has ended.
// "<id>.path" appears complete or not at all: it is written as "<id>.path.partial" and renamed. A
// recovery is listed when both files exist; the content file is removed first.
constexpr uint64_t FILE_RECOVERY_NAME_CAPACITY = 40;

struct FileRecoveryFiles {
    int32_t directory_descriptor;
    int32_t content_descriptor;
    char content_name[FILE_RECOVERY_NAME_CAPACITY];
    char path_name[FILE_RECOVERY_NAME_CAPACITY];
    char partial_path_name[FILE_RECOVERY_NAME_CAPACITY];
};

// Step b of the in-place rewrite: makes both files and forces them and their directory to stable
// storage. After any other result than Ok nothing is left of them; file_recovery_files_close is
// called in every case.
FileResult file_recovery_files_create(FileOperations *operations, FileRecoveryFiles *files, const EncodedText *text,
                                      String path, uint8_t *buffer, uint8_t *read_buffer, JobControl *control);
// Step d. False when the content file could not be removed, so that the recovery is still listed.
bool file_recovery_files_remove(FileOperations *operations, FileRecoveryFiles *files);
void file_recovery_files_close(FileRecoveryFiles *files);

// The recovery directory, "<UserDirectory::State>/recovery", as a path with a terminating zero
// (PATH_MAX bytes). False when the state directory is unknown or the path does not fit.
bool file_recovery_directory_format(char *path);
// Opens the recovery directory with `flags` and without following a link at its name; with
// `should_create` the state directory and the recovery directory are made when they are missing
// (mode 0700). Returns the descriptor, or -1 with errno.
int32_t file_recovery_directory_open(FileOperations *operations, int32_t flags, bool should_create);
// Renames `name` of the recovery directory into its directory "unused" (file.h says under which
// name and what the directory keeps). False when that failed: the name stays where it is. Forces
// nothing to stable storage: the caller does that once for all it sets aside.
bool file_recovery_set_aside(int32_t directory_descriptor, const char *name);

// Sets aside the content file `content_name` of a rewrite when the record of its path is missing
// and no rewrite holds its lock; what the rewrite had written of that record goes. True when the
// file was set aside.
bool file_recovery_content_set_aside(int32_t directory_descriptor, const char *content_name);

// The hash that the records of recovery files are checked with: FNV-1a of 64 bits, continued from
// `hash` (FILE_CHECK_HASH_START for the first bytes). Any change of one byte changes it.
constexpr uint64_t FILE_CHECK_HASH_START = 0xCBF29CE484222325ull;
uint64_t file_check_hash_add(uint64_t hash, const uint8_t *bytes, uint64_t size);

// The record of a save (file.h, file_save): made before the temporary file, written again at
// each of its states, removed when the save has put the file in place or cleaned up. Every
// function does nothing for a record that could not be made; none of them fails a save.
enum struct FileSaveRecordState : uint32_t {
    Intent = 1,     // the temporary name was free and is about to be made with O_EXCL
    Created = 2,    // the temporary file is the one with the recorded device and inode
    Complete = 3,   // it holds everything, forced to stable storage and read back
};

struct FileSaveRecord {
    int32_t descriptor;             // -1 when the save has no record
    int32_t directory_descriptor;   // the recovery directory
    char name[64];
    char target_directory[PATH_MAX];
    String path;
    FileIdentity expected_identity;
};

void file_save_record_begin(FileSaveRecord *record, uint64_t owner_id, int32_t target_directory_descriptor, String path,
                            const FileIdentity *expected_identity);
// `temporary_status` is null for Intent.
void file_save_record_write(FileSaveRecord *record, FileSaveRecordState state, const char *temporary_name,
                            const struct stat *temporary_status, uint64_t text_size);
void file_save_record_end(FileSaveRecord *record);
