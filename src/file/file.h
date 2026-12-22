#pragma once

#include "base/base.h"
#include "base/job_control.h"
#include "base/memory.h"
#include "text/document.h"

// Loading and saving files. Two promises hold on every path, including every failure:
//   - What was loaded never changes underneath the document, whatever happens to the file later.
//   - A path always holds either the complete old file or the complete new one, never a mixture
//     and never a truncated file. The one exception is an in-place rewrite (see file_save), which
//     happens only on request and only after the complete new content is durable in a recovery file.
// Wherever a directory is forced to stable storage, a file system that does not support that for a
// directory (the sync answers ENOTSUP, EOPNOTSUPP or EINVAL, as some network and FAT volumes do)
// has done what it can and the step has succeeded. Any other failure of such a sync, an input or
// output error above all, is a failure of the step it belongs to.
// Every function here may block for as long as the file is large, so they are called from jobs.
// A file whose content is not on the disk yet (one that a cloud provider downloads on demand) is
// waited for; a pipe or a device is never waited for.
// The process must not exit while file_save runs.

enum struct FileResult : uint8_t {
    Ok,
    NotFound,
    AccessDenied,
    IsDirectory,
    NotRegularFile,             // device, socket, pipe...
    TooLarge,                   // larger than the caller's limit
    NoSpace,
    SystemError,                // any other failure the OS reported
    ArenaFull,
    ChangedOnDisk,              // the file is not the one that was expected; nothing was replaced
    VerifyFailed,               // what was written does not read back as what was meant
    NotEncodable,               // UTF-16 was requested for text that is not valid UTF-8
    NeedsInPlaceRewrite,        // the file can only be saved by an in-place rewrite, which was not requested
    InPlaceRewriteIncomplete,   // the file is neither the old nor the new one; a recovery file holds the new content
    Cancelled,
    TooManyOpenFiles,           // the process or the system has no file descriptor left
};
// After every result except Ok and InPlaceRewriteIncomplete the old file is intact.

// What fstat() said about a file when cx last read or wrote it. A later difference means someone
// else changed the file.
struct FileIdentity {
    uint64_t device;
    uint64_t inode;
    uint64_t size;
    int64_t modified_nanoseconds;
    uint32_t mode;
    bool is_present;
};

// Ok with is_present false when nothing exists at `path`.
FileResult file_identity_read(String path, FileIdentity *identity);
// Compares is_present, device, inode, size and modified_nanoseconds. `mode` does not count: a
// changed permission bit is not changed content.
bool file_identity_equals(const FileIdentity *a, const FileIdentity *b);

enum struct FileEncoding : uint8_t {
    Utf8,
    Utf16LittleEndian,
    Utf16BigEndian,
};

enum struct LineTerminator : uint8_t {
    LineFeed,
    CarriageReturnLineFeed,
};

constexpr uint64_t FILE_MEMORY_LOAD_SIZE_LIMIT = 64ull << 20;
constexpr uint64_t FILE_LINE_TERMINATOR_SAMPLE_SIZE = 1ull << 20;
constexpr uint32_t FILE_LOAD_ATTEMPT_LIMIT = 3;
// The largest extended attribute that file_save carries over to the file it writes.
constexpr uint64_t FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT = 16ull << 20;

// The text of a file as a document holds it, and what was removed or converted to get it.
struct FileText {
    String bytes;   // UTF-8 without the byte order mark
    FileEncoding encoding;
    bool has_byte_order_mark;
    // The more frequent line terminator in the first FILE_LINE_TERMINATOR_SAMPLE_SIZE bytes;
    // LineFeed when there is none.
    LineTerminator line_terminator;
    bool has_mixed_line_terminators;   // both occur in those bytes
    // False when the bytes are not valid UTF-8. The document still holds them exactly and they are
    // saved back exactly; they are only drawn as escapes.
    bool is_valid_utf8;
    // The file starts with a UTF-16 or UTF-32 byte order mark but was kept byte for byte. One typed
    // byte would shift every code unit behind it, so the application opens such a file read-only.
    bool is_unconverted;
};

// Decodes the bytes of a file. file_load does exactly this, and the content of a file at the base
// (a git blob) goes through it before it becomes a Document, so both sides of a diff are decoded alike.
//
// A UTF-8 byte order mark is removed and remembered. Bytes that start with a UTF-16 byte order mark
// (FF FE or FE FF, but not the UTF-32 marks FF FE 00 00 and 00 00 FE FF), are at most
// FILE_MEMORY_LOAD_SIZE_LIMIT long and convert to UTF-8 and back to the identical bytes are
// converted. Everything else is kept byte for byte and reports Utf8 without a byte order mark,
// whatever it starts with, so that saving writes the same bytes back.
//
// `text->bytes` lies inside `file_bytes` when nothing was converted and in `arena` otherwise.
// O(file_bytes.size). Returns Ok, ArenaFull or Cancelled; `control` may be null.
FileResult file_text_decode(String file_bytes, Arena *arena, FileText *text, JobControl *control);

struct FileContent {
    FileText text;   // text.bytes is in write-protected memory
    // What file_content_destroy needs.
    uint8_t *memory;
    uint64_t memory_size;
    bool is_mapped;

    FileIdentity identity;
    // The process may not write to the file; saving it needs should_replace_read_only_file.
    bool is_read_only;
};

// Loads `path` (symbolic links are followed). `size_limit` bounds the file size (TooLarge beyond
// it). `control` may be null.
//
// Files up to FILE_MEMORY_LOAD_SIZE_LIMIT are read into memory. Larger ones are mapped (PROT_READ,
// MAP_PRIVATE) from a private copy that always lives in the user's cache directory: a clone of the
// opened file when it is on the same volume (instant, shares storage with the file until either
// changes), otherwise a full copy (NoSpace when it does not fit). The private copy has mode 0600
// and is unlinked as soon as it has been created and opened, a full copy before its first byte is
// written, so nothing is left behind even when cx dies while copying. No file is ever mapped from
// where the user keeps it: a volume that goes away must not take the process with it.
//
// The pages of a mapping are not in the footprint of the process, but its page tables are: 1/2048
// of the file size once every page has been read, 128 MB for a file of 256 GB. A page that the
// system has taken back, as it does when the file is larger than the memory of the machine, is
// read again by the thread that touches it: the main loop thread, when a frame shows that place.
//
// `identity` is fstat() of the descriptor the content comes from, taken before the first byte is
// read or the private copy is made; it is never the identity of the private copy. After the last
// byte fstat() is called again. When the two differ, the content may be a mixture of two versions
// and the load starts over, FILE_LOAD_ATTEMPT_LIMIT attempts in all; the last attempt's content is
// returned with the identity from before its read, so that the next comparison reports the file as
// changed.
FileResult file_load(String path, uint64_t size_limit, FileContent *content, JobControl *control);
void file_content_destroy(FileContent *content);

constexpr int64_t FILE_PRIVATE_COPY_LEFTOVER_AGE_SECONDS = 60;

// Removes the private copies that stayed in the user's cache directory because a process died
// between creating one and unlinking it; such a leftover holds storage once the file it was cloned
// from changes. The application calls this in a job when it starts.
//
// Only a regular file with the name file_load gives a private copy, "load-<16 hexadecimal digits>",
// is removed, and only when its status last changed more than
// FILE_PRIVATE_COPY_LEFTOVER_AGE_SECONDS ago (a clone has every other time of the file it was made
// from): a younger one may belong to an editor that is about to unlink it. Everything else in the
// directory stays, and a directory that does not exist is not created.
//
// Returns Ok, also when there is no cache directory; Cancelled, with some leftovers removed; the
// failure of opening or reading the directory; or, after it has tried all, the failure of the
// first leftover that it could not remove. Reads the directory once for every 256 leftovers.
// `control` may be null.
FileResult file_private_copy_remove_leftovers(JobControl *control);

struct FileSaveRequest {
    String path;
    const DocumentSnapshot *snapshot;
    FileEncoding encoding;
    bool has_byte_order_mark;
    // The identity recorded when the file was loaded or last saved; is_present == false for a file
    // that is expected not to exist yet.
    FileIdentity expected_identity;
    bool should_overwrite_changed_file;
    bool should_replace_read_only_file;
    bool should_rewrite_in_place;
    // FileRecoveryOwner.id of the editor, for the record of the temporary file (below); 0 for a
    // save without a record.
    uint64_t recovery_owner_id;
};

struct FileSaveOutcome {
    // fstat() of the descriptor that was written, once the file has its name (some file systems
    // number a file by its directory entry); never stat() of the path.
    FileIdentity identity;
    bool has_changed_owner;   // the owner or group of the old file could not be kept
    // The system denied reading extended attributes of the old file, which the process had open:
    // the file has none of them, or not all.
    bool has_unread_extended_attributes;
};

// Writes the snapshot to request->path (symbolic links are followed: the link stays, its target is
// replaced; directories are searched and never read, so none of them has to be readable). UTF-16
// is produced only from valid UTF-8 (NotEncodable otherwise); nothing is ever
// substituted. After Ok the content on disk is request->snapshot->state_id, which is the value the
// application records as saved. At most one file_save per path runs at a time; the caller holds
// back a second request until the first has returned. `control` may be null.
//
//   1. Compares the file with expected_identity: ChangedOnDisk on a difference unless
//      should_overwrite_changed_file. When the file exists and the process may not write to it
//      (faccessat with W_OK and AT_EACCESS): AccessDenied unless should_replace_read_only_file.
//      When the file has more than one hard link, or its directory does not allow creating files,
//      steps 2 to 5 would lose the links or cannot run: NeedsInPlaceRewrite unless
//      should_rewrite_in_place, otherwise the in-place rewrite below.
//   2. Creates the temporary file ".cx-save-<8 hexadecimal digits>-<file name cut to 200 bytes>"
//      (cut where a code point ends, so that the name stays valid UTF-8)
//      with O_EXCL in the directory of the file the path resolves to, with mode 0600 when it
//      replaces a file and 0666 (so that the umask applies) when it does not; writes everything and
//      forces it to stable storage (F_FULLFSYNC; fsync() where the file system does not implement
//      that and answers ENOTSUP, ENOTTY or EINVAL).
//   3. Reads the temporary file back and compares it with what the snapshot encodes to:
//      VerifyFailed on a difference.
//   4. Gives the temporary file, in this order: every extended attribute of the old file that
//      xattr_preserve_for_intent keeps for XATTR_OPERATION_INTENT_SAVE or for
//      XATTR_OPERATION_INTENT_COPY, which leaves out only what the system hands on to neither:
//      the resource fork, the Finder's information and com.apple.quarantine belong to the file
//      and stay (first, because the permission bits and the access control list may
//      forbid writing them), its owner and group (fchown; when they cannot be kept the save goes on
//      and has_changed_owner is set), its permission bits (fchmod), its flags UF_HIDDEN and
//      UF_NODUMP (fchflags), its creation time (fsetattrlist with ATTR_CMN_CRTIME) and its access
//      control list (acl_get_fd, acl_set_fd). An attribute or list the file system refuses is
//      skipped, and so is an extended attribute larger than FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT:
//      only content can fail a save. The modification time is never copied.
//      Extended attributes and the access control list are read through a descriptor of the old
//      file. Reading extended attributes is a right of its own, which the permission bits give
//      with the read permission and a descriptor that is open for reading does not carry. An old
//      file whose owner lacks that permission, which the process opens only for writing or reads
//      by the grace of its access control list, has it added (fchmod on that descriptor, which
//      only its owner may do) while its extended attributes are read, and gets its own bits back
//      before the save goes on. Its extended attributes are not kept when that permission cannot
//      be added or does not let them be read, as when an entry of the list denies just that
//      (readextattr): the save goes on and has_unread_extended_attributes is set. An old file that
//      the process may open neither for reading nor for writing hands on neither extended
//      attributes nor its access control list, and the new file keeps the entries its directory
//      lets it inherit: permission bits are never changed through a name, which could lead to
//      another file by then.
//   5. Checks again and replaces in one step where the volume can. A file expected not to exist is
//      put in place with renamex_np(RENAME_EXCL) on a volume with VOL_CAP_INT_RENAME_EXCL; EEXIST
//      gives ChangedOnDisk. Otherwise stat() once more (ChangedOnDisk when the file is not
//      expected_identity and should_overwrite_changed_file is false, with nothing swapped), then, on a
//      volume with VOL_CAP_INT_RENAME_SWAP: renamex_np(RENAME_SWAP), then fstatat() of the old file,
//      now under the temporary name; when it is not expected_identity and
//      should_overwrite_changed_file is false, the two are swapped back and the result is
//      ChangedOnDisk, else the old file is unlinked. What comes back under the temporary name
//      from a swap back is removed only when it is the temporary file as it was written: when
//      another program replaced or wrote the path meanwhile, its file returns to the path.
//      Without the capability the step needs, or when the call answers ENOTSUP all the same:
//      rename(). Then the directory is forced to stable storage. The rename is the
//      point of no return: from then on cancel requests are ignored, and a failure to sync the
//      directory does not change the result, which is Ok.
//
// On a failure before step 5 the temporary file is removed. After a crash it is left where it is,
// and a save with recovery_owner_id has left a record of it for the next start
// (file_save_recover_leftovers): cx never deletes a temporary file that it cannot prove to have
// created.
//
// The record of a save with recovery_owner_id: "<owner id>-<id>.save" in the recovery directory
// (below, "Recovery files of unsaved documents"), mode 0600. It is made before step 2 and says
// which name, in which directory, the temporary file is about to get (a name nothing has at that
// moment); as soon as the file is made, it says which device and inode that file has; after step
// 3, that the file holds everything; and it is removed when the save has put the file in place or
// has removed it. A save pays 13 system calls for it, none of which forces anything to stable
// storage and none of which counts for the fault points of the tests: opening the recovery
// directory, the path of the target's directory, making the record, looking that the temporary
// name is free, fstat of the temporary file, three writes of at most 10 KB, the unlink and three
// closes. A record that cannot be made or written changes nothing about the save, and a record
// that a power loss took or left half written only means that the temporary file stays where it
// is, as it did before there were records.
//
// The in-place rewrite:
//   a. NoSpace unless the volume has at least the new size free (blocks shared with a clone or a
//      file system snapshot need new space when they are overwritten).
//   b. The complete new content is written to "<UserDirectory::State>/recovery/<id>.content"
//      and the path of the file to "<id>.path"; both and their directory are forced to stable
//      storage, and the content file is read back and compared (VerifyFailed). Then a. is checked
//      once more, because the recovery files may lie on the same volume (NoSpace; they are removed).
//   c. The file is compared once more as in step 1 (ChangedOnDisk, also when the path leads to
//      another file now; the recovery files are removed). Then it is overwritten from offset 0
//      without O_TRUNC, cut to the new size, forced to stable storage and, only when that
//      succeeded, read back and compared.
//   d. The two recovery files are removed.
// From the first overwritten byte on, cancel requests are ignored and every failure returns
// InPlaceRewriteIncomplete with outcome->identity describing the file as it is now.
// A file the process may not write to and that should_replace_read_only_file lets it save has the
// owner's read and write permission added while the rewrite runs and gets its own bits back after.
FileResult file_save(const FileSaveRequest *request, FileSaveOutcome *outcome, JobControl *control);

struct FileRecovery {
    String path;            // the file whose in-place rewrite did not finish: request->path, made absolute
    String recovery_path;   // holds the complete content that was being saved
};

// The in-place rewrites that did not finish (crash, power loss, disk error), for the application to
// offer at startup and after InPlaceRewriteIncomplete. At most `recovery_limit` are listed.
// A rewrite that is still running holds a lock on its recovery file and is not listed. What a
// rewrite left behind in step b or d, when the file it was saving is complete, cannot be offered:
// a record of a path without its content file is removed here; a content file without the record
// of its path may hold text of the user and stays until file_document_recovery_list sets it aside.
FileResult file_recovery_list(uint32_t recovery_limit, Arena *arena, FileRecovery **recoveries, uint32_t *recovery_count);
// Removes a recovery file and the record of its path.
void file_recovery_discard(String recovery_path);

// Recovery files of unsaved documents: the complete text of a document that differs from its file,
// kept in "<UserDirectory::State>/recovery" so that a kill, a crash or a power loss costs the user
// no more than what was typed since the last one was written. The application decides when one is
// written and offers at its next start what an editor that died left behind; this module writes,
// lists, loads and removes them. Nothing here ever writes to a file of the user.
//
// Who owns what. An editor that runs holds one descriptor for all of this, whatever it has open:
// the exclusive lock (flock) on "<owner id>.owner" in the recovery directory. Every recovery file
// of an unsaved document carries the id of its owner in its name,
// "<owner id>-<recovery id>.unsaved" (ids are 16 hexadecimal digits), and belongs to that editor
// for as long as the lock is held: nobody else lists, loads, removes or replaces it. The lock goes
// with the process, however it ends; a file whose owner holds no lock, or has no lock file, is
// left behind and is what file_document_recovery_list lists. The lock file is found by its name:
// when the recovery directory or the lock file is removed under an editor that runs, the editor
// goes on writing its recovery files (the directory is made again) but owns them no longer, and
// the start of another editor lists them as left behind while their text is still open in the
// first. No text is lost by that; it is offered where nobody asked for it. On a file system
// without locks nobody can own anything: file_recovery_owner_open fails, and no recovery file is
// written.
// The lock of a rewrite (file_recovery_list) is another one and stays what it is: it is the
// descriptor the rewrite writes its content file through, held only while it runs.
//
// The recovery directory and every name in it are opened without following a symbolic link; a
// recovery directory that is a link, or is no directory, is refused. Every file is made with
// mode 0600, the directories with 0700.
struct FileRecoveryOwner {
    uint64_t id;          // 0 while the owner is not open
    int32_t descriptor;   // holds the lock; meaningful only while id is not 0
};

// Makes the recovery directory when it is missing and takes the lock of a new owner. Returns Ok,
// or the failure of the step that failed (SystemError on a file system without locks).
FileResult file_recovery_owner_open(FileRecoveryOwner *owner);
// Gives up the lock as an editor does that ends in order: its lock file is removed first. What
// the owner has not removed of its recovery files is left behind for the next start to list; a
// recovery directory that holds nothing any more is removed.
void file_recovery_owner_close(FileRecoveryOwner *owner);
// Gives up the lock as a process does that dies: the descriptor is closed and nothing else
// happens. For tests, which have no other way to end an editor without its ending code.
void file_recovery_owner_abandon(FileRecoveryOwner *owner);

// The largest text a recovery file of an unsaved document holds: what file_load reads into
// memory. A larger snapshot is refused (TooLarge), and a larger file is none.
constexpr uint64_t FILE_DOCUMENT_RECOVERY_SIZE_LIMIT = FILE_MEMORY_LOAD_SIZE_LIMIT;
constexpr uint64_t FILE_DOCUMENT_RECOVERY_PATH_SIZE_LIMIT = 8192;
// The entries of the recovery directory that one file_document_recovery_list reads. A directory
// with more is listed as far as that; the rest waits for a start that finds fewer.
constexpr uint32_t FILE_RECOVERY_DIRECTORY_ENTRY_LIMIT = 4096;
// What "<recovery directory>/unused" keeps at most: files that were set aside, and bytes in them.
// One more makes the oldest go, and so does one that brings the bytes above the limit; the newest
// always stays.
constexpr uint32_t FILE_RECOVERY_UNUSED_COUNT_LIMIT = 16;
constexpr uint64_t FILE_RECOVERY_UNUSED_SIZE_LIMIT = 256ull << 20;

struct FileDocumentRecoveryRequest {
    const FileRecoveryOwner *owner;
    // Names the recovery file among those of the owner: the application picks one per document
    // and writes each later state of the document under the same id, in place of the earlier one.
    uint64_t id;
    String path;                    // the file of the document, absolute; empty for a document without a file
    FileIdentity expected_identity; // what the document expects on disk (FileSaveRequest.expected_identity)
    const DocumentSnapshot *snapshot;
};

// Writes the snapshot as the recovery file `id` of the owner: the bytes of the document as they
// are in memory (UTF-8, whatever encoding its file has), behind a record of what a restore needs:
// the path, the expected identity, when it was written (the clock of the system, in seconds), the
// size of the content and a hash of it, and a hash of the record itself.
//
// The file is written as "<name>.partial" (removed first when that name exists, then made with
// O_EXCL, so that nothing is ever written through a name somebody else put there), forced to
// stable storage, renamed to its name in one step, and the directory is forced to stable storage.
// At every moment, and after a kill at any step, the name holds the complete earlier recovery
// file or the complete new one. After any result but Ok the earlier file is what it was and the
// partial one is removed. Returns Ok, Cancelled (looked at between two transfers of 1 MB and once
// more before the file is put in place; also the result when the partial file is gone by then
// and a cancel request is found, which is how file_document_recovery_remove_name stops a write),
// NoSpace, TooManyOpenFiles, TooLarge for a text above FILE_DOCUMENT_RECOVERY_SIZE_LIMIT or a path
// above FILE_DOCUMENT_RECOVERY_PATH_SIZE_LIMIT, or the failure of the step that failed.
// O(size of the snapshot); one pass over the content. `control` may be null.
FileResult file_document_recovery_write(const FileDocumentRecoveryRequest *request, JobControl *control);
// Removes the recovery files `ids` of the owner, and what a write of each may have left, and
// forces the directory to stable storage once. Ok also when there was none of them; otherwise the
// failure of the first that could not be removed, after all were tried.
FileResult file_document_recovery_remove(const FileRecoveryOwner *owner, const uint64_t *ids, uint32_t id_count);
// Takes the names of the recovery file `id` of the owner away at once and forces nothing to
// stable storage: four system calls, whatever the size of the file, so that the main loop thread
// can call it. After it a kill finds no such file, also when a write of that file runs: request
// its cancellation first, and it either finds its partial file gone or had put it in place before
// the name went. file_document_recovery_remove makes that hold after a power loss as well.
// Failures are for that call to report.
void file_document_recovery_remove_name(const FileRecoveryOwner *owner, uint64_t id);

// What an editor that died left behind for one document, as it is after the listing editor took it.
struct FileDocumentRecovery {
    uint64_t id;                      // names it among the recovery files of the owner that listed it
    String recovery_path;             // the file that holds the text
    String path;                      // the file of the document; empty for a document without a file
    FileIdentity expected_identity;
    uint64_t size;                    // of the text
    int64_t written_seconds;
    uint64_t age_seconds;             // how long before the listing it was written; 0 when the clock says later
};

// The bytes one file_document_recovery_list reads at most before it leaves the rest of the
// directory to a later start, plus the file it is reading when it gets there.
constexpr uint64_t FILE_DOCUMENT_RECOVERY_LIST_READ_SIZE_LIMIT = 2ull << 30;

struct FileDocumentRecoveryList {
    FileDocumentRecovery *recoveries;   // in the arena, their strings too
    uint32_t recovery_count;
    // More were found than the limit, than the entries that are read, or than the bytes that are read.
    bool has_more;
    uint32_t saved_count;               // removed, because the file of the document holds exactly that text
    // Files that hold text and cannot be offered were renamed into `unused_directory`.
    uint32_t set_aside_count;
    uint32_t set_aside_failure_count;   // and these could not be: they stay where they are
    String unused_directory;            // in the arena
};

// Lists the recovery files that editors which no longer run left behind, at most `recovery_limit`
// of them, in the order they were written in, and makes each of them a recovery file of `owner`
// (renamed in one step to a name of that owner, which no file has yet; `id` and `recovery_path`
// are the new ones). From then on the file is what every recovery file of a running editor is:
// no other editor lists, loads or removes it, file_document_recovery_write with that id replaces
// it, file_document_recovery_remove removes it, and when the owner ends without removing it the
// next start lists it again. Of two editors that list at the same time, one gets each file. An
// `owner` with id 0 is opened when the first file is found that is to be listed, so that a start
// that finds nothing holds no lock and makes no directory; when that fails, the failure is the
// result and nothing is listed.
//
// A listed file has a record whose hash holds and a content of the recorded size and hash: the
// content of every file is read once, and once more together with the file of its document when
// that file has the same size. The call reads at most FILE_RECOVERY_DIRECTORY_ENTRY_LIMIT
// entries of the directory, each with a bounded number of system calls that never wait for a pipe
// or a device, and at most FILE_DOCUMENT_RECOVERY_LIST_READ_SIZE_LIMIT bytes plus one file.
//
// A recovery file whose text is, byte for byte, what the file of its document holds now is
// removed: its text is saved (an editor that was killed between its save and the removal of the
// recovery file leaves such a one). A document whose file is not UTF-8 without a byte order mark
// is not recognized that way, and is listed.
//
// What is in the directory and cannot be listed:
//   - Everything of an owner that still holds its lock is left alone, and so is everything of an
//     owner whose lock file cannot be looked at for another reason than its absence.
//   - A file with the name of a recovery file that is none (a directory, a pipe, a symbolic link,
//     a record whose hash does not hold, a content that is cut or does not have its hash) is set
//     aside: renamed to "<recovery directory>/unused/<16 hexadecimal digits of the time>-<name>".
//     It is the name that is renamed, never what a link leads to. Nothing that may hold text of
//     the user is removed unasked, except to keep the unused directory within its two limits.
//   - "<name>.partial" of a dead owner is what a write did not finish: it is removed. The complete
//     earlier recovery file of that document, if there was one, is listed.
//   - The content file of a rewrite that has no record of its path and that no rewrite holds
//     locked is set aside in the same way.
//   - The lock file of a dead owner is removed.
//   - Every other name is not looked at.
// Returns Ok, also when there is no recovery directory; ArenaFull, with the arena as it was;
// Cancelled; or the failure of opening or reading the directory. `control` may be null.
FileResult file_document_recovery_list(FileRecoveryOwner *owner, uint32_t recovery_limit, Arena *arena,
                                       FileDocumentRecoveryList *list, JobControl *control);
// Reads the text of a listed recovery file into write-protected memory of its own, as file_load
// does for a file: content->text describes it, content->identity is not present. The record and
// the content are checked once more; a file that fails now is set aside as above and the result
// is VerifyFailed. Other results: Ok, NotFound when the file is gone, Cancelled, or the failure
// of the step that failed. `control` may be null.
FileResult file_document_recovery_load(const FileDocumentRecovery *recovery, FileContent *content, JobControl *control);
// Removes a listed recovery file. Ok also when it is gone already.
FileResult file_document_recovery_discard(const FileDocumentRecovery *recovery);

// What file_save_recover_leftovers did with the temporary files of saves that were killed.
struct FileSaveLeftovers {
    uint32_t offered_count;    // complete: each is a recovery file of an unsaved document now, and gone
    uint32_t removed_count;    // incomplete: removed
    uint32_t finished_count;   // old files that a swap had left under the temporary name: removed, as step 5 does
    // Complete and no text that a recovery file can hold (larger than
    // FILE_DOCUMENT_RECOVERY_SIZE_LIMIT, or not readable): left where they are, without a record.
    uint32_t kept_count;
    String kept_path;          // the first of them, in the arena
    bool has_more;             // records are left for a later start
};

// The complete temporary files that one call makes recovery files.
constexpr uint32_t FILE_SAVE_LEFTOVER_OFFER_LIMIT = 16;

// Deals with the records of saves whose editors no longer run (their owner holds no lock); call
// it before file_document_recovery_list, which then lists what this made. For each record, while
// it holds the record locked so that of two editors one does it:
//   - No file has the recorded name in the recorded directory: the save cleaned up or finished.
//   - The file there is the temporary file (the recorded device and inode) and the record says it
//     is complete, with the size the save wrote: its text, as file_load reads it, is written as
//     the recovery file "<owner id>-<id>.unsaved" of the dead owner, for the path of the save and
//     the identity the save expected there, and then the temporary file is removed. So it is
//     offered at this start like the text of any unsaved document, and nothing is put into the
//     file of the user unasked. A file of another size is not what the save left: it stays.
//   - It is the temporary file and not complete: it is removed. So is an empty file with that
//     name when the record was written before the file was made: only the save can have made it.
//   - The name holds the file that the save expected at its path, and the path holds the temporary
//     file: the kill came between the swap of step 5 and the removal of the old file, which is
//     done now.
//   - Anything else with that name is not the save's: it is never touched.
// Then the record is removed, except where a later start is to try again (no space, no
// descriptor, cancelled, more than FILE_SAVE_LEFTOVER_OFFER_LIMIT). A file named like a temporary
// file that no record names is never looked at. Reads at most
// FILE_RECOVERY_DIRECTORY_ENTRY_LIMIT entries of the recovery directory; each record costs a
// bounded number of system calls, and each complete temporary file one file_load and one
// file_document_recovery_write of at most FILE_DOCUMENT_RECOVERY_SIZE_LIMIT.
// Returns Ok, also without a recovery directory; Cancelled; or the failure of opening or reading
// the directory. `arena` is left as it was except for kept_path. `control` may be null.
FileResult file_save_recover_leftovers(Arena *arena, FileSaveLeftovers *leftovers, JobControl *control);

// Small-file helpers for settings, themes and session state.
// Reads a whole file of at most `size_limit` bytes into `arena`.
FileResult file_read_all(String path, uint64_t size_limit, Arena *arena, String *content);
// Replaces `path` with `content` through a temporary file that is forced to stable storage and an
// atomic rename; creates missing parent directories. Symbolic links are followed as in file_save,
// and a file that is replaced hands on its permission bits and nothing else.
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
// Stops after `entry_limit` entries and sets `is_truncated`, which says that the directory has
// more entries than `entry_limit` and nothing else. The directory is read once, O(entries): what
// is added to it or removed from it during the call may or may not be listed, and never makes the
// list truncated. Besides each entry and its name the arena is charged 10 more bytes.
FileResult directory_list(String path, uint32_t entry_limit, Arena *arena, DirectoryEntry **entries, uint32_t *entry_count,
                          bool *is_truncated);

// The absolute path with symbolic links, "." and ".." resolved and every component spelled as it is
// stored on disk (case and Unicode normalization), copied into `arena`. NotFound when it does not
// exist. Every path that enters the application goes through this before it is compared or stored.
FileResult file_path_resolve(String path, Arena *arena, String *resolved_path);

enum struct UserDirectory : uint8_t {
    Settings,   // "~/.config/cx": settings and themes, edited by the user
    State,      // "~/Library/Application Support/cx": session state and recovery files
    Cache,      // "~/Library/Caches/cx": disposable; private copies of large files
};
// The directory, created with mode 0700 when it is missing, copied into `arena`. When the environment variable
// CX_USER_DIRECTORY is set, the three are its subdirectories "settings", "state" and "cache"; tests
// and headless runs set it so that they never touch the user's own.
// The path is absolute and has single separators and none at its end. A relative CX_USER_DIRECTORY
// (or home directory) is resolved against the working directory each time a path is made from it
// (SystemError when that is unknown), and its empty and "." components are left out; ".." and
// symbolic links stay as they are written.
FileResult user_directory_path(UserDirectory directory, Arena *arena, String *path);

// Fault injection for tests. The system calls that file_save and file_write_all make on the file
// system are counted from 0 within each call; the one at `operation_index` either fails as a disk
// error would (EIO, the call is not made), or ends the process on the spot the way a crash would
// (SIGKILL before the call is made; a test runs that in a child process and looks at what is left),
// or fails as something the file system does not support (ENOTSUP, the call is not made, and a
// sync does not go on to fsync()), or waits (before that call and before every call after it, it
// writes a byte to file_fault_wait_descriptors[0] and reads one from file_fault_wait_descriptors[1];
// a test that holds the other ends changes files as another program would between the two).
// A call and its repetitions after a signal or a short transfer are one operation; close() is none.
enum struct FileFaultKind : uint8_t {
    None,
    Fail,
    Exit,
    Unsupported,
    Wait,
};
struct FileFault {
    FileFaultKind kind;
    uint64_t operation_index;
};
extern FileFault file_fault;
extern int32_t file_fault_wait_descriptors[2];
// How many operations the most recent file_save or file_write_all counted, for a test to learn
// from a call without a fault which indices exist.
extern std::atomic<uint64_t> file_fault_operation_count;
// Makes file_load copy where it would clone, so that a test reaches the full copy without a second volume.
extern bool file_fault_is_clone_refused;
// How far the clock of file_private_copy_remove_leftovers is ahead, so that a test has old
// leftovers without waiting.
extern int64_t file_fault_time_advance_seconds;
