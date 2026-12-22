#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/acl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base/string.h"
#include "file/file.h"
#include "file/file_internal.h"
#include "text/document.h"

static const char RECOVERY_DIRECTORY_NAME[] = "recovery";
static const char UNUSED_DIRECTORY_NAME[] = "unused";
static const char OWNER_SUFFIX[] = ".owner";
static const char UNSAVED_SUFFIX[] = ".unsaved";
static const char UNSAVED_PARTIAL_SUFFIX[] = ".unsaved.partial";
static const char SAVE_SUFFIX[] = ".save";
static const char REWRITE_CONTENT_SUFFIX[] = ".content";
constexpr uint32_t ID_DIGIT_COUNT = 16;
constexpr uint32_t OWNER_ATTEMPT_LIMIT = 16;
// "<owner id>-<recovery id>.unsaved.partial" and a terminating zero fit.
constexpr uint64_t RECOVERY_ENTRY_NAME_CAPACITY = 56;
// The entries of the unused directory that one trim looks at.
constexpr uint32_t UNUSED_ENTRY_LIMIT = 1024;

// The record in front of the text of an unsaved document, every number in the byte order of the
// machine: magic (16 bytes), version (4), size of the path (4), then of the expected identity the
// device, the inode, the size and the modification time (8 each), the mode (4) and whether it is
// present (4), the time of writing (8), the size of the content (8), its hash (8), the path, and
// the hash of all these bytes (8).
static const char UNSAVED_MAGIC[] = "cx unsaved text\n";
constexpr uint64_t UNSAVED_MAGIC_SIZE = 16;
constexpr uint32_t UNSAVED_VERSION = 1;
constexpr uint64_t UNSAVED_RECORD_FIXED_SIZE = 88;
constexpr uint64_t UNSAVED_RECORD_HASH_SIZE = 8;
constexpr uint64_t UNSAVED_RECORD_SIZE_LIMIT =
    UNSAVED_RECORD_FIXED_SIZE + FILE_DOCUMENT_RECOVERY_PATH_SIZE_LIMIT + UNSAVED_RECORD_HASH_SIZE;

struct UnsavedRecord {
    FileIdentity expected_identity;
    int64_t written_seconds;
    uint64_t content_size;
    uint64_t content_hash;
    uint64_t record_size;
    uint64_t path_size;
    uint8_t path[FILE_DOCUMENT_RECOVERY_PATH_SIZE_LIMIT];
};

enum struct RecoveryEntryKind : uint8_t {
    None,
    Owner,
    Unsaved,
    UnsavedPartial,
    RewriteContent,
    Save,
};

enum struct OwnerState : uint8_t {
    Dead,
    Alive,
    Unknown,
};

enum struct UnsavedFileState : uint8_t {
    Usable,
    Gone,
    Unusable,    // no recovery file: set aside
    Failed,      // could not be looked at; errno says why
    Cancelled,
};

uint64_t file_check_hash_add(uint64_t hash, const uint8_t *bytes, uint64_t size) {
    for (uint64_t offset = 0; offset < size; offset += 1) hash = (hash ^ bytes[offset]) * 0x100000001B3ull;
    return hash;
}

bool file_recovery_directory_format(char *path) {
    return file_user_directory_format(UserDirectory::State, string_literal(RECOVERY_DIRECTORY_NAME), path);
}

int32_t file_recovery_directory_open(FileOperations *operations, int32_t flags, bool should_create) {
    char state_path[PATH_MAX];
    if (!file_user_directory_format(UserDirectory::State, {}, state_path)) {
        errno = ENOENT;
        return -1;
    }
    int32_t state_descriptor = should_create ? file_operation_open_directory(operations, AT_FDCWD, state_path, 0700)
                                             : file_operation_open(operations, AT_FDCWD, state_path, O_SEARCH, 0);
    if (state_descriptor < 0) return -1;
    int32_t open_flags = flags | O_DIRECTORY | O_NOFOLLOW;
    int32_t descriptor = file_operation_open(operations, state_descriptor, RECOVERY_DIRECTORY_NAME, open_flags, 0);
    if (descriptor < 0 && errno == ENOENT && should_create) {
        if (!file_operation_is_failing(operations) &&
            (mkdirat(state_descriptor, RECOVERY_DIRECTORY_NAME, 0700) == 0 || errno == EEXIST)) {
            file_operation_sync_directory(operations, state_descriptor);
            descriptor = file_operation_open(operations, state_descriptor, RECOVERY_DIRECTORY_NAME, open_flags, 0);
        }
    }
    int32_t error = errno;
    file_descriptor_close(state_descriptor);
    errno = error;
    return descriptor;
}

static bool hexadecimal_id_parse(String digits, uint64_t *id) {
    if (digits.size != ID_DIGIT_COUNT) return false;
    for (uint32_t digit_index = 0; digit_index < ID_DIGIT_COUNT; digit_index += 1) {
        uint8_t digit = digits.data[digit_index];
        if (!((digit >= '0' && digit <= '9') || (digit >= 'A' && digit <= 'F'))) return false;
    }
    return string_parse_hexadecimal_uint64(digits, id);
}

static void owner_name_format(uint64_t owner_id, char *name) {
    StringBuilder builder = {(uint8_t *)name, 0, RECOVERY_ENTRY_NAME_CAPACITY - 1, false};
    string_builder_append_hexadecimal(&builder, owner_id, ID_DIGIT_COUNT);
    string_builder_append(&builder, string_literal(OWNER_SUFFIX));
    name[builder.size] = 0;
}

static void unsaved_name_format(uint64_t owner_id, uint64_t id, String suffix, char *name) {
    StringBuilder builder = {(uint8_t *)name, 0, RECOVERY_ENTRY_NAME_CAPACITY - 1, false};
    string_builder_append_hexadecimal(&builder, owner_id, ID_DIGIT_COUNT);
    string_builder_append_byte(&builder, '-');
    string_builder_append_hexadecimal(&builder, id, ID_DIGIT_COUNT);
    string_builder_append(&builder, suffix);
    name[builder.size] = 0;
}

// The kind of a name of the recovery directory, with the owner it names where it names one.
static RecoveryEntryKind recovery_entry_kind(String name, uint64_t *owner_id) {
    uint64_t id = 0;
    *owner_id = 0;
    if (name.size <= ID_DIGIT_COUNT || !hexadecimal_id_parse(string_slice(name, 0, ID_DIGIT_COUNT), &id)) {
        return RecoveryEntryKind::None;
    }
    String rest = string_slice(name, ID_DIGIT_COUNT, name.size);
    if (string_equals(rest, string_literal(REWRITE_CONTENT_SUFFIX))) return RecoveryEntryKind::RewriteContent;
    *owner_id = id;
    if (string_equals(rest, string_literal(OWNER_SUFFIX))) return RecoveryEntryKind::Owner;
    if (rest.size <= 1 + ID_DIGIT_COUNT || rest.data[0] != '-' ||
        !hexadecimal_id_parse(string_slice(rest, 1, 1 + ID_DIGIT_COUNT), &id)) {
        return RecoveryEntryKind::None;
    }
    String suffix = string_slice(rest, 1 + ID_DIGIT_COUNT, rest.size);
    if (string_equals(suffix, string_literal(UNSAVED_SUFFIX))) return RecoveryEntryKind::Unsaved;
    if (string_equals(suffix, string_literal(UNSAVED_PARTIAL_SUFFIX))) return RecoveryEntryKind::UnsavedPartial;
    if (string_equals(suffix, string_literal(SAVE_SUFFIX))) return RecoveryEntryKind::Save;
    return RecoveryEntryKind::None;
}

static bool error_is_missing_lock(int32_t error) {
    return error == ENOTSUP || error == EOPNOTSUPP;
}

static FileResult owner_open_run(FileOperations *operations, FileRecoveryOwner *owner) {
    int32_t directory_descriptor = file_recovery_directory_open(operations, O_SEARCH, true);
    if (directory_descriptor < 0) return file_result_from_errno(errno);
    FileResult result = FileResult::SystemError;
    for (uint32_t attempt_index = 0; attempt_index < OWNER_ATTEMPT_LIMIT; attempt_index += 1) {
        uint64_t id = ((uint64_t)arc4random() << 32) | arc4random();
        if (id == 0) continue;
        char name[RECOVERY_ENTRY_NAME_CAPACITY];
        owner_name_format(id, name);
        int32_t descriptor = file_operation_open(operations, directory_descriptor, name,
                                                 O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_EXLOCK, 0600);
        if (descriptor < 0 && errno == ENOENT) {
            // An owner that closed took the empty directory away after it was opened here.
            file_descriptor_close(directory_descriptor);
            directory_descriptor = file_recovery_directory_open(operations, O_SEARCH, true);
            if (directory_descriptor < 0) return file_result_from_errno(errno);
            continue;
        }
        if (descriptor < 0) {
            if (errno == EEXIST) continue;
            int32_t open_error = errno;
            // A file system without locks refuses the lock after it has made the file.
            if (error_is_missing_lock(open_error)) unlinkat(directory_descriptor, name, 0);
            result = error_is_missing_lock(open_error) ? FileResult::SystemError : file_result_from_errno(open_error);
            break;
        }
        // file_document_recovery_list removes the lock file of a dead owner while it holds the
        // lock, and it may have got the lock between the making of this file and the locking of it.
        struct stat status;
        if (fstat(descriptor, &status) != 0 || status.st_nlink == 0) {
            file_descriptor_close(descriptor);
            continue;
        }
        owner->id = id;
        owner->descriptor = descriptor;
        result = FileResult::Ok;
        break;
    }
    file_descriptor_close(directory_descriptor);
    return result;
}

FileResult file_recovery_owner_open(FileRecoveryOwner *owner) {
    *owner = {};
    FileOperations operations = {};
    FileResult result = owner_open_run(&operations, owner);
    file_fault_operation_count.store(operations.count, std::memory_order_relaxed);
    return result;
}

void file_recovery_owner_close(FileRecoveryOwner *owner) {
    if (owner->id == 0) return;
    int32_t directory_descriptor = file_recovery_directory_open(nullptr, O_SEARCH, false);
    if (directory_descriptor >= 0) {
        char name[RECOVERY_ENTRY_NAME_CAPACITY];
        owner_name_format(owner->id, name);
        unlinkat(directory_descriptor, name, 0);
        file_descriptor_close(directory_descriptor);
    }
    file_recovery_owner_abandon(owner);
    // The directory goes with its last entry; with anything in it, this fails and it stays.
    char state_path[PATH_MAX];
    if (!file_user_directory_format(UserDirectory::State, {}, state_path)) return;
    int32_t state_descriptor = file_operation_open(nullptr, AT_FDCWD, state_path, O_SEARCH, 0);
    if (state_descriptor < 0) return;
    unlinkat(state_descriptor, RECOVERY_DIRECTORY_NAME, AT_REMOVEDIR);
    file_descriptor_close(state_descriptor);
}

void file_recovery_owner_abandon(FileRecoveryOwner *owner) {
    if (owner->id != 0) file_descriptor_close(owner->descriptor);
    *owner = {};
}

// Whether the owner still runs. With `should_remove` the lock file of a dead owner is removed
// while this call holds its lock.
static OwnerState owner_state_read(int32_t directory_descriptor, uint64_t owner_id, bool should_remove) {
    char name[RECOVERY_ENTRY_NAME_CAPACITY];
    owner_name_format(owner_id, name);
    int32_t descriptor =
        file_operation_open(nullptr, directory_descriptor, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_EXLOCK, 0);
    if (descriptor >= 0) {
        if (should_remove) unlinkat(directory_descriptor, name, 0);
        file_descriptor_close(descriptor);
        return OwnerState::Dead;
    }
    if (errno == ENOENT || error_is_missing_lock(errno)) return OwnerState::Dead;
    return errno == EAGAIN ? OwnerState::Alive : OwnerState::Unknown;
}

static void bytes_put_uint64(uint8_t *bytes, uint64_t *offset, uint64_t value) {
    memcpy(bytes + *offset, &value, sizeof(value));
    *offset += sizeof(value);
}

static void bytes_put_uint32(uint8_t *bytes, uint64_t *offset, uint32_t value) {
    memcpy(bytes + *offset, &value, sizeof(value));
    *offset += sizeof(value);
}

static uint64_t bytes_take_uint64(const uint8_t *bytes, uint64_t *offset) {
    uint64_t value;
    memcpy(&value, bytes + *offset, sizeof(value));
    *offset += sizeof(value);
    return value;
}

static uint32_t bytes_take_uint32(const uint8_t *bytes, uint64_t *offset) {
    uint32_t value;
    memcpy(&value, bytes + *offset, sizeof(value));
    *offset += sizeof(value);
    return value;
}

// Writes the record to `bytes` (UNSAVED_RECORD_SIZE_LIMIT bytes) and returns its size.
static uint64_t unsaved_record_format(const FileDocumentRecoveryRequest *request, int64_t written_seconds,
                                      uint64_t content_size, uint64_t content_hash, uint8_t *bytes) {
    uint64_t offset = 0;
    memcpy(bytes, UNSAVED_MAGIC, UNSAVED_MAGIC_SIZE);
    offset += UNSAVED_MAGIC_SIZE;
    bytes_put_uint32(bytes, &offset, UNSAVED_VERSION);
    bytes_put_uint32(bytes, &offset, (uint32_t)request->path.size);
    const FileIdentity *identity = &request->expected_identity;
    bytes_put_uint64(bytes, &offset, identity->device);
    bytes_put_uint64(bytes, &offset, identity->inode);
    bytes_put_uint64(bytes, &offset, identity->size);
    bytes_put_uint64(bytes, &offset, (uint64_t)identity->modified_nanoseconds);
    bytes_put_uint32(bytes, &offset, identity->mode);
    bytes_put_uint32(bytes, &offset, identity->is_present ? 1 : 0);
    bytes_put_uint64(bytes, &offset, (uint64_t)written_seconds);
    bytes_put_uint64(bytes, &offset, content_size);
    bytes_put_uint64(bytes, &offset, content_hash);
    ASSERT(offset == UNSAVED_RECORD_FIXED_SIZE);
    if (request->path.size > 0) memcpy(bytes + offset, request->path.data, request->path.size);
    offset += request->path.size;
    bytes_put_uint64(bytes, &offset, file_check_hash_add(FILE_CHECK_HASH_START, bytes, offset));
    return offset;
}

// Reads the record at the start of `bytes`. False when they do not start with a record whose
// hash holds.
static bool unsaved_record_parse(const uint8_t *bytes, uint64_t size, UnsavedRecord *record) {
    if (size < UNSAVED_RECORD_FIXED_SIZE + UNSAVED_RECORD_HASH_SIZE) return false;
    if (memcmp(bytes, UNSAVED_MAGIC, UNSAVED_MAGIC_SIZE) != 0) return false;
    uint64_t offset = UNSAVED_MAGIC_SIZE;
    if (bytes_take_uint32(bytes, &offset) != UNSAVED_VERSION) return false;
    record->path_size = bytes_take_uint32(bytes, &offset);
    if (record->path_size > FILE_DOCUMENT_RECOVERY_PATH_SIZE_LIMIT) return false;
    record->record_size = UNSAVED_RECORD_FIXED_SIZE + record->path_size + UNSAVED_RECORD_HASH_SIZE;
    if (size < record->record_size) return false;
    FileIdentity *identity = &record->expected_identity;
    *identity = {};
    identity->device = bytes_take_uint64(bytes, &offset);
    identity->inode = bytes_take_uint64(bytes, &offset);
    identity->size = bytes_take_uint64(bytes, &offset);
    identity->modified_nanoseconds = (int64_t)bytes_take_uint64(bytes, &offset);
    identity->mode = bytes_take_uint32(bytes, &offset);
    uint32_t is_present = bytes_take_uint32(bytes, &offset);
    if (is_present > 1) return false;
    identity->is_present = is_present == 1;
    record->written_seconds = (int64_t)bytes_take_uint64(bytes, &offset);
    record->content_size = bytes_take_uint64(bytes, &offset);
    record->content_hash = bytes_take_uint64(bytes, &offset);
    memcpy(record->path, bytes + offset, record->path_size);
    offset += record->path_size;
    uint64_t hash = file_check_hash_add(FILE_CHECK_HASH_START, bytes, offset);
    if (bytes_take_uint64(bytes, &offset) != hash) return false;
    // A path is absolute and has no zero byte, or there is none.
    if (record->path_size > 0 && (record->path[0] != '/' || memchr(record->path, 0, record->path_size) != nullptr))
        return false;
    return true;
}

// Looks at the recovery file `name`: its record, and its content, which is hashed and, when
// `content` is not null, read into memory reserved here (`content` and `content_memory_size` get
// it, for the caller to release unless the state is Usable). `buffer` is FILE_TRANSFER_SIZE bytes.
static UnsavedFileState unsaved_file_read(int32_t directory_descriptor, const char *name, UnsavedRecord *record,
                                          uint8_t *buffer, uint8_t **content, JobControl *control) {
    int32_t descriptor = file_operation_open(nullptr, directory_descriptor, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0);
    if (descriptor < 0) {
        if (errno == ENOENT) return UnsavedFileState::Gone;
        // A symbolic link answers ELOOP: the name is no recovery file.
        return errno == ELOOP ? UnsavedFileState::Unusable : UnsavedFileState::Failed;
    }
    UnsavedFileState state = UnsavedFileState::Usable;
    struct stat status;
    if (fstat(descriptor, &status) != 0) {
        state = UnsavedFileState::Failed;
    } else if (!S_ISREG(status.st_mode)) {
        state = UnsavedFileState::Unusable;
    }
    uint64_t file_size = state == UnsavedFileState::Usable ? (uint64_t)status.st_size : 0;
    if (state == UnsavedFileState::Usable) {
        file_descriptor_set_blocking(descriptor);
        uint64_t head_size = minimum(file_size, UNSAVED_RECORD_SIZE_LIMIT);
        int64_t read_size = file_operation_read(nullptr, descriptor, buffer, head_size, 0);
        if (read_size < 0) {
            state = UnsavedFileState::Failed;
        } else if (!unsaved_record_parse(buffer, (uint64_t)read_size, record) ||
                   record->content_size > FILE_DOCUMENT_RECOVERY_SIZE_LIMIT ||
                   file_size - record->record_size != record->content_size) {
            state = UnsavedFileState::Unusable;
        }
    }
    uint8_t *memory = nullptr;
    if (state == UnsavedFileState::Usable) {
        if (content != nullptr) memory = memory_reserve(record->content_size);
        uint64_t hash = FILE_CHECK_HASH_START;
        uint64_t done_size = 0;
        while (done_size < record->content_size && state == UnsavedFileState::Usable) {
            if (job_control_is_cancel_requested(control)) {
                state = UnsavedFileState::Cancelled;
                break;
            }
            uint64_t transfer_size = minimum(record->content_size - done_size, FILE_TRANSFER_SIZE);
            uint8_t *target = memory != nullptr ? memory + done_size : buffer;
            int64_t read_size =
                file_operation_read(nullptr, descriptor, target, transfer_size, record->record_size + done_size);
            if (read_size < 0) {
                state = UnsavedFileState::Failed;
            } else if ((uint64_t)read_size != transfer_size) {
                state = UnsavedFileState::Unusable;
            } else {
                hash = file_check_hash_add(hash, target, transfer_size);
                done_size += transfer_size;
                job_control_add_done_size(control, transfer_size);
            }
        }
        if (state == UnsavedFileState::Usable && hash != record->content_hash) state = UnsavedFileState::Unusable;
    }
    int32_t error = errno;
    file_descriptor_close(descriptor);
    if (state != UnsavedFileState::Usable && memory != nullptr) {
        memory_release(memory, record->content_size);
        memory = nullptr;
    }
    if (content != nullptr) *content = memory;
    errno = error;
    return state;
}

// True for a name that file_recovery_set_aside gives: 16 hexadecimal digits, '-', and more.
static bool unused_name_is_valid(String name) {
    uint64_t time = 0;
    return name.size > ID_DIGIT_COUNT + 1 && name.data[ID_DIGIT_COUNT] == '-' &&
           hexadecimal_id_parse(string_slice(name, 0, ID_DIGIT_COUNT), &time);
}

// Removes the oldest entries of the unused directory until it is within its limits. `directory`
// is closed here.
static void unused_directory_trim(DIR *directory) {
    int32_t descriptor = dirfd(directory);
    for (uint32_t round = 0; round < UNUSED_ENTRY_LIMIT; round += 1) {
        uint32_t count = 0;
        uint64_t total_size = 0;
        char oldest_name[NAME_MAX + 1] = {};
        rewinddir(directory);
        for (uint32_t entry_index = 0; entry_index < UNUSED_ENTRY_LIMIT; entry_index += 1) {
            struct dirent *entry = readdir(directory);
            if (entry == nullptr) break;
            if (!unused_name_is_valid({(const uint8_t *)entry->d_name, entry->d_namlen})) continue;
            struct stat status;
            if (fstatat(descriptor, entry->d_name, &status, AT_SYMLINK_NOFOLLOW) != 0) continue;
            count += 1;
            if (S_ISREG(status.st_mode)) total_size += (uint64_t)status.st_size;
            // The names start with their time, so the oldest is the smallest.
            if (oldest_name[0] == 0 || strcmp(entry->d_name, oldest_name) < 0)
                memcpy(oldest_name, entry->d_name, entry->d_namlen + 1u);
        }
        bool is_within_limits = count <= FILE_RECOVERY_UNUSED_COUNT_LIMIT && total_size <= FILE_RECOVERY_UNUSED_SIZE_LIMIT;
        if (is_within_limits || count <= 1) break;
        // What cannot be removed (a directory with entries) would be found again and again.
        if (unlinkat(descriptor, oldest_name, 0) != 0 && unlinkat(descriptor, oldest_name, AT_REMOVEDIR) != 0) break;
    }
    closedir(directory);
}

bool file_recovery_set_aside(int32_t directory_descriptor, const char *name) {
    if (mkdirat(directory_descriptor, UNUSED_DIRECTORY_NAME, 0700) != 0 && errno != EEXIST) return false;
    int32_t unused_descriptor =
        file_operation_open(nullptr, directory_descriptor, UNUSED_DIRECTORY_NAME, O_RDONLY | O_DIRECTORY | O_NOFOLLOW, 0);
    if (unused_descriptor < 0) return false;
    struct timespec now = {};
    clock_gettime(CLOCK_REALTIME, &now);
    char unused_name[NAME_MAX + 1];
    StringBuilder builder = {(uint8_t *)unused_name, 0, NAME_MAX, false};
    string_builder_append_hexadecimal(&builder, (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec,
                                      ID_DIGIT_COUNT);
    string_builder_append_byte(&builder, '-');
    string_builder_append(&builder, string_from_c_string(name));
    unused_name[builder.size] = 0;
    bool is_set_aside = !builder.is_truncated && renameat(directory_descriptor, name, unused_descriptor, unused_name) == 0;
    DIR *directory = is_set_aside ? fdopendir(unused_descriptor) : nullptr;
    if (directory != nullptr) {
        unused_directory_trim(directory);
    } else {
        file_descriptor_close(unused_descriptor);
    }
    return is_set_aside;
}

static int64_t clock_seconds_now() {
    struct timespec now = {};
    clock_gettime(CLOCK_REALTIME, &now);
    return (int64_t)now.tv_sec + file_fault_time_advance_seconds;
}

static FileResult document_recovery_write_run(FileOperations *operations, const FileDocumentRecoveryRequest *request,
                                              JobControl *control) {
    if (request->owner == nullptr || request->owner->id == 0) return FileResult::SystemError;
    if (request->path.size > FILE_DOCUMENT_RECOVERY_PATH_SIZE_LIMIT) return FileResult::TooLarge;
    EncodedText text;
    FileResult result = encoded_text_measure(&text, request->snapshot, FileEncoding::Utf8, false, control);
    if (result != FileResult::Ok) return result;
    if (text.size > FILE_DOCUMENT_RECOVERY_SIZE_LIMIT) return FileResult::TooLarge;
    int32_t directory_descriptor = file_recovery_directory_open(operations, O_SEARCH, true);
    if (directory_descriptor < 0) return file_result_from_errno(errno);

    char name[RECOVERY_ENTRY_NAME_CAPACITY];
    char partial_name[RECOVERY_ENTRY_NAME_CAPACITY];
    unsaved_name_format(request->owner->id, request->id, string_literal(UNSAVED_SUFFIX), name);
    unsaved_name_format(request->owner->id, request->id, string_literal(UNSAVED_PARTIAL_SUFFIX), partial_name);
    file_operation_unlink(operations, directory_descriptor, partial_name);
    int32_t descriptor =
        file_operation_open(operations, directory_descriptor, partial_name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (descriptor < 0) {
        result = file_result_from_errno(errno);
        file_descriptor_close(directory_descriptor);
        return result;
    }

    uint64_t record_size = UNSAVED_RECORD_FIXED_SIZE + request->path.size + UNSAVED_RECORD_HASH_SIZE;
    job_control_set_total_size(control, text.size);
    if (file_operation_reserve(operations, descriptor, record_size + text.size) != 0 && errno == ENOSPC) {
        result = FileResult::NoSpace;
    }
    uint8_t *buffer = memory_reserve(FILE_TRANSFER_SIZE);
    uint64_t content_hash = FILE_CHECK_HASH_START;
    EncodedTextCursor cursor = {};
    uint64_t offset = record_size;
    while (result == FileResult::Ok) {
        if (job_control_is_cancel_requested(control)) {
            result = FileResult::Cancelled;
            break;
        }
        String bytes = encoded_text_next(&text, &cursor, buffer);
        if (bytes.size == 0) break;
        if (file_operation_write(operations, descriptor, bytes.data, bytes.size, offset) != 0) {
            result = file_result_from_errno(errno);
            break;
        }
        content_hash = file_check_hash_add(content_hash, bytes.data, bytes.size);
        offset += bytes.size;
        job_control_add_done_size(control, bytes.size);
    }
    if (result == FileResult::Ok) {
        ASSERT(offset == record_size + text.size);
        ASSERT(UNSAVED_RECORD_SIZE_LIMIT <= FILE_TRANSFER_SIZE);
        uint64_t written_size = unsaved_record_format(request, clock_seconds_now(), text.size, content_hash, buffer);
        ASSERT(written_size == record_size);
        if (file_operation_write(operations, descriptor, buffer, record_size, 0) != 0)
            result = file_result_from_errno(errno);
    }
    memory_release(buffer, FILE_TRANSFER_SIZE);
    if (result == FileResult::Ok && file_operation_sync(operations, descriptor) != 0) result = file_result_from_errno(errno);
    file_descriptor_close(descriptor);
    if (result == FileResult::Ok && job_control_is_cancel_requested(control)) result = FileResult::Cancelled;
    if (result == FileResult::Ok && file_operation_rename(operations, directory_descriptor, partial_name, name, 0) != 0) {
        // Whoever asked the write to stop may have taken the partial file away already.
        result = errno == ENOENT && job_control_is_cancel_requested(control) ? FileResult::Cancelled
                                                                             : file_result_from_errno(errno);
    }
    if (result == FileResult::Ok) {
        file_operation_sync_directory(operations, directory_descriptor);
    } else {
        file_operation_unlink(operations, directory_descriptor, partial_name);
    }
    file_descriptor_close(directory_descriptor);
    return result;
}

FileResult file_document_recovery_write(const FileDocumentRecoveryRequest *request, JobControl *control) {
    FileOperations operations = {};
    FileResult result = document_recovery_write_run(&operations, request, control);
    file_fault_operation_count.store(operations.count, std::memory_order_relaxed);
    return result;
}

FileResult file_document_recovery_remove(const FileRecoveryOwner *owner, const uint64_t *ids, uint32_t id_count) {
    if (owner == nullptr || owner->id == 0 || id_count == 0) return FileResult::Ok;
    int32_t directory_descriptor = file_recovery_directory_open(nullptr, O_SEARCH, false);
    if (directory_descriptor < 0) return errno == ENOENT ? FileResult::Ok : file_result_from_errno(errno);
    char name[RECOVERY_ENTRY_NAME_CAPACITY];
    FileResult result = FileResult::Ok;
    for (uint32_t id_index = 0; id_index < id_count; id_index += 1) {
        unsaved_name_format(owner->id, ids[id_index], string_literal(UNSAVED_SUFFIX), name);
        if (unlinkat(directory_descriptor, name, 0) != 0 && errno != ENOENT && result == FileResult::Ok) {
            result = file_result_from_errno(errno);
        }
        unsaved_name_format(owner->id, ids[id_index], string_literal(UNSAVED_PARTIAL_SUFFIX), name);
        unlinkat(directory_descriptor, name, 0);
    }
    if (file_operation_sync_directory(nullptr, directory_descriptor) != 0 && result == FileResult::Ok) {
        result = file_result_from_errno(errno);
    }
    file_descriptor_close(directory_descriptor);
    return result;
}

void file_document_recovery_remove_name(const FileRecoveryOwner *owner, uint64_t id) {
    if (owner == nullptr || owner->id == 0) return;
    int32_t directory_descriptor = file_recovery_directory_open(nullptr, O_SEARCH, false);
    if (directory_descriptor < 0) return;
    char name[RECOVERY_ENTRY_NAME_CAPACITY];
    // The partial file first: a write that runs either finds it gone or has put it in place by
    // now, under the name that goes next.
    unsaved_name_format(owner->id, id, string_literal(UNSAVED_PARTIAL_SUFFIX), name);
    unlinkat(directory_descriptor, name, 0);
    unsaved_name_format(owner->id, id, string_literal(UNSAVED_SUFFIX), name);
    unlinkat(directory_descriptor, name, 0);
    file_descriptor_close(directory_descriptor);
}

struct RecoveryEntryName {
    char name[RECOVERY_ENTRY_NAME_CAPACITY];
    RecoveryEntryKind kind;
    uint64_t owner_id;
};

// The state of an owner, asked once for a run of entries of the same owner.
struct OwnerStateCache {
    uint64_t owner_id;
    OwnerState state;
    bool is_known;
};

static OwnerState owner_state_cached(OwnerStateCache *cache, int32_t directory_descriptor, uint64_t owner_id) {
    if (!cache->is_known || cache->owner_id != owner_id) {
        cache->owner_id = owner_id;
        cache->state = owner_state_read(directory_descriptor, owner_id, false);
        cache->is_known = true;
    }
    return cache->state;
}

// Whether the file at `path` holds, byte for byte, the content of the recovery file `name`, whose
// record is `record`. Both buffers are FILE_TRANSFER_SIZE bytes. Anything that cannot be read is
// not equal.
static bool unsaved_file_equals_file(int32_t directory_descriptor, const char *name, const UnsavedRecord *record,
                                     uint8_t *buffer, uint8_t *file_buffer, JobControl *control) {
    char path[PATH_MAX];
    if (record->path_size == 0 || record->path_size >= sizeof(path)) return false;
    memcpy(path, record->path, record->path_size);
    path[record->path_size] = 0;
    int32_t file_descriptor = file_operation_open(nullptr, AT_FDCWD, path, O_RDONLY | O_NONBLOCK | O_NOCTTY, 0);
    if (file_descriptor < 0) return false;
    struct stat status;
    bool is_equal =
        fstat(file_descriptor, &status) == 0 && S_ISREG(status.st_mode) && (uint64_t)status.st_size == record->content_size;
    int32_t descriptor = is_equal ? file_operation_open(nullptr, directory_descriptor, name, O_RDONLY | O_NOFOLLOW, 0) : -1;
    is_equal = descriptor >= 0;
    uint64_t done_size = 0;
    while (is_equal && done_size < record->content_size) {
        uint64_t transfer_size = minimum(record->content_size - done_size, FILE_TRANSFER_SIZE);
        is_equal =
            !job_control_is_cancel_requested(control) &&
            file_operation_read(nullptr, descriptor, buffer, transfer_size, record->record_size + done_size) ==
                (int64_t)transfer_size &&
            file_operation_read(nullptr, file_descriptor, file_buffer, transfer_size, done_size) == (int64_t)transfer_size &&
            memcmp(buffer, file_buffer, transfer_size) == 0;
        done_size += transfer_size;
    }
    if (descriptor >= 0) file_descriptor_close(descriptor);
    file_descriptor_close(file_descriptor);
    return is_equal;
}

// Gives the recovery file `name` of a dead owner to `owner` under a name of its own; `id` gets
// the id it has there. False when the file is gone or cannot be renamed.
static bool unsaved_file_adopt(int32_t directory_descriptor, const char *name, const FileRecoveryOwner *owner, uint64_t *id,
                               char *adopted_name) {
    uint64_t dead_owner_id = 0;
    String name_text = string_from_c_string(name);
    if (recovery_entry_kind(name_text, &dead_owner_id) != RecoveryEntryKind::Unsaved) return false;
    if (!hexadecimal_id_parse(string_slice(name_text, ID_DIGIT_COUNT + 1, 2 * ID_DIGIT_COUNT + 1), id)) return false;
    for (uint32_t attempt = 0; attempt < OWNER_ATTEMPT_LIMIT; attempt += 1) {
        unsaved_name_format(owner->id, *id, string_literal(UNSAVED_SUFFIX), adopted_name);
        if (renameatx_np(directory_descriptor, name, directory_descriptor, adopted_name, RENAME_EXCL) == 0) return true;
        if (errno != EEXIST) return false;
        do {
            *id = ((uint64_t)arc4random() << 32) | arc4random();
        } while (*id == 0);
    }
    return false;
}

FileResult file_document_recovery_list(FileRecoveryOwner *owner, uint32_t recovery_limit, Arena *arena,
                                       FileDocumentRecoveryList *list, JobControl *control) {
    *list = {};
    char directory_path[PATH_MAX];
    if (!file_recovery_directory_format(directory_path)) return FileResult::SystemError;
    int32_t directory_descriptor = file_recovery_directory_open(nullptr, O_RDONLY, false);
    if (directory_descriptor < 0) return errno == ENOENT ? FileResult::Ok : file_result_from_errno(errno);
    DIR *directory = fdopendir(directory_descriptor);
    if (directory == nullptr) {
        file_descriptor_close(directory_descriptor);
        return FileResult::SystemError;
    }
    uint64_t arena_used_size = arena->used_size;
    FileResult result = FileResult::Ok;

    // The names are collected first: a directory that changes under readdir() may skip entries.
    RecoveryEntryName *names = arena_allocate_array<RecoveryEntryName>(arena, FILE_RECOVERY_DIRECTORY_ENTRY_LIMIT);
    FileDocumentRecovery *recoveries = arena_allocate_array<FileDocumentRecovery>(arena, recovery_limit);
    list->unused_directory = path_join(string_from_c_string(directory_path), string_literal(UNUSED_DIRECTORY_NAME), arena);
    if (names == nullptr || recoveries == nullptr || list->unused_directory.data == nullptr) result = FileResult::ArenaFull;
    uint32_t name_count = 0;
    for (uint32_t entry_index = 0; result == FileResult::Ok; entry_index += 1) {
        if (entry_index == FILE_RECOVERY_DIRECTORY_ENTRY_LIMIT) {
            list->has_more = true;
            break;
        }
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == nullptr) {
            if (errno != 0) result = FileResult::SystemError;
            break;
        }
        RecoveryEntryName *name = &names[name_count];
        name->kind = recovery_entry_kind({(const uint8_t *)entry->d_name, entry->d_namlen}, &name->owner_id);
        if (name->kind == RecoveryEntryKind::None) continue;
        memcpy(name->name, entry->d_name, entry->d_namlen + 1u);
        name_count += 1;
    }

    uint8_t *buffer = memory_reserve(2 * FILE_TRANSFER_SIZE);
    uint64_t read_size = 0;
    int64_t now_seconds = clock_seconds_now();
    OwnerStateCache owner_cache = {};
    for (uint32_t name_index = 0; name_index < name_count && result == FileResult::Ok; name_index += 1) {
        const RecoveryEntryName *name = &names[name_index];
        if (job_control_is_cancel_requested(control)) {
            result = FileResult::Cancelled;
            break;
        }
        if (name->kind == RecoveryEntryKind::Owner) {
            owner_state_read(directory_descriptor, name->owner_id, true);
            continue;
        }
        if (name->kind == RecoveryEntryKind::RewriteContent) {
            if (file_recovery_content_set_aside(directory_descriptor, name->name)) list->set_aside_count += 1;
            continue;
        }
        if (name->kind == RecoveryEntryKind::Save) continue;
        if (owner_state_cached(&owner_cache, directory_descriptor, name->owner_id) != OwnerState::Dead) continue;
        if (name->kind == RecoveryEntryKind::UnsavedPartial) {
            unlinkat(directory_descriptor, name->name, 0);
            continue;
        }
        if (list->recovery_count == recovery_limit || read_size >= FILE_DOCUMENT_RECOVERY_LIST_READ_SIZE_LIMIT) {
            list->has_more = true;
            continue;
        }
        UnsavedRecord record = {};
        UnsavedFileState state = unsaved_file_read(directory_descriptor, name->name, &record, buffer, nullptr, control);
        // What was read of a file that turned out unusable is at most this as well.
        read_size += minimum<uint64_t>(record.content_size, FILE_DOCUMENT_RECOVERY_SIZE_LIMIT) + UNSAVED_RECORD_SIZE_LIMIT;
        if (state == UnsavedFileState::Cancelled) result = FileResult::Cancelled;
        if (state == UnsavedFileState::Unusable) {
            if (file_recovery_set_aside(directory_descriptor, name->name)) {
                list->set_aside_count += 1;
            } else {
                list->set_aside_failure_count += 1;
            }
        }
        if (state != UnsavedFileState::Usable) continue;
        if (unsaved_file_equals_file(directory_descriptor, name->name, &record, buffer, buffer + FILE_TRANSFER_SIZE,
                                     control)) {
            read_size += 2 * record.content_size;
            if (unlinkat(directory_descriptor, name->name, 0) == 0) list->saved_count += 1;
            continue;
        }
        if (owner->id == 0) {
            result = file_recovery_owner_open(owner);
            if (result != FileResult::Ok) break;
        }
        uint64_t id = 0;
        char adopted_name[RECOVERY_ENTRY_NAME_CAPACITY];
        if (!unsaved_file_adopt(directory_descriptor, name->name, owner, &id, adopted_name)) continue;
        FileDocumentRecovery *recovery = &recoveries[list->recovery_count];
        *recovery = {};
        recovery->id = id;
        recovery->recovery_path = path_join(string_from_c_string(directory_path), string_from_c_string(adopted_name), arena);
        recovery->path = string_copy({record.path, record.path_size}, arena);
        recovery->expected_identity = record.expected_identity;
        recovery->size = record.content_size;
        recovery->written_seconds = record.written_seconds;
        recovery->age_seconds = now_seconds > record.written_seconds ? (uint64_t)(now_seconds - record.written_seconds) : 0;
        if (recovery->recovery_path.data == nullptr || recovery->path.data == nullptr) {
            result = FileResult::ArenaFull;
            break;
        }
        list->recovery_count += 1;
    }
    memory_release(buffer, 2 * FILE_TRANSFER_SIZE);
    // Once for everything that was set aside: a power loss that takes it back costs a later
    // start the same work again, and nothing else.
    if (list->set_aside_count > 0) file_operation_sync_directory(nullptr, directory_descriptor);
    closedir(directory);
    if (result != FileResult::Ok) {
        // What was given to the owner already stays its: the next start lists it again.
        arena_rewind(arena, arena_used_size);
        *list = {};
        return result;
    }
    // Oldest first, and the same order whatever order the directory gives its entries in.
    for (uint32_t index = 1; index < list->recovery_count; index += 1) {
        FileDocumentRecovery moved = recoveries[index];
        uint32_t target_index = index;
        while (target_index > 0 && (recoveries[target_index - 1].written_seconds > moved.written_seconds ||
                                    (recoveries[target_index - 1].written_seconds == moved.written_seconds &&
                                     string_compare(recoveries[target_index - 1].path, moved.path) > 0))) {
            recoveries[target_index] = recoveries[target_index - 1];
            target_index -= 1;
        }
        recoveries[target_index] = moved;
    }
    list->recoveries = recoveries;
    return FileResult::Ok;
}

// The name of a listed recovery file in the recovery directory. False for any other path: only
// what file_document_recovery_list hands out is loaded or removed.
static bool document_recovery_name(const FileDocumentRecovery *recovery, char *name) {
    char directory_path[PATH_MAX];
    if (!file_recovery_directory_format(directory_path)) return false;
    String directory = string_from_c_string(directory_path);
    String path = recovery->recovery_path;
    if (!path_is_inside(directory, path) || path.size <= directory.size + 1) return false;
    String file_name = string_slice(path, directory.size + 1, path.size);
    uint64_t owner_id = 0;
    if (recovery_entry_kind(file_name, &owner_id) != RecoveryEntryKind::Unsaved) return false;
    memcpy(name, file_name.data, file_name.size);
    name[file_name.size] = 0;
    return true;
}

FileResult file_document_recovery_load(const FileDocumentRecovery *recovery, FileContent *content, JobControl *control) {
    *content = {};
    char name[RECOVERY_ENTRY_NAME_CAPACITY];
    if (!document_recovery_name(recovery, name)) return FileResult::NotFound;
    int32_t directory_descriptor = file_recovery_directory_open(nullptr, O_SEARCH, false);
    if (directory_descriptor < 0) return file_result_from_errno(errno);
    uint8_t *buffer = memory_reserve(FILE_TRANSFER_SIZE);
    UnsavedRecord record;
    uint8_t *memory = nullptr;
    job_control_set_total_size(control, recovery->size);
    UnsavedFileState state = unsaved_file_read(directory_descriptor, name, &record, buffer, &memory, control);
    int32_t read_error = errno;
    memory_release(buffer, FILE_TRANSFER_SIZE);
    FileResult result = FileResult::Ok;
    if (state == UnsavedFileState::Gone) result = FileResult::NotFound;
    if (state == UnsavedFileState::Failed) result = file_result_from_errno(read_error);
    if (state == UnsavedFileState::Cancelled) result = FileResult::Cancelled;
    if (state == UnsavedFileState::Unusable) {
        if (file_recovery_set_aside(directory_descriptor, name))
            file_operation_sync_directory(nullptr, directory_descriptor);
        result = FileResult::VerifyFailed;
    }
    file_descriptor_close(directory_descriptor);
    if (result != FileResult::Ok) return result;

    FileTextFormat format = {};
    file_text_keep(&content->text, {memory, record.content_size}, &format);
    result = file_text_scan(&content->text, control);
    if (result != FileResult::Ok) {
        memory_release(memory, record.content_size);
        *content = {};
        return result;
    }
    memory_set_writable(memory, memory_round_up_to_page(maximum<uint64_t>(record.content_size, 1)), false);
    content->memory = memory;
    content->memory_size = record.content_size;
    return FileResult::Ok;
}

FileResult file_document_recovery_discard(const FileDocumentRecovery *recovery) {
    char name[RECOVERY_ENTRY_NAME_CAPACITY];
    if (!document_recovery_name(recovery, name)) return FileResult::NotFound;
    int32_t directory_descriptor = file_recovery_directory_open(nullptr, O_SEARCH, false);
    if (directory_descriptor < 0) return errno == ENOENT ? FileResult::Ok : file_result_from_errno(errno);
    FileResult result = FileResult::Ok;
    if (unlinkat(directory_descriptor, name, 0) != 0 && errno != ENOENT) result = file_result_from_errno(errno);
    if (file_operation_sync_directory(nullptr, directory_descriptor) != 0 && result == FileResult::Ok) {
        result = file_result_from_errno(errno);
    }
    file_descriptor_close(directory_descriptor);
    return result;
}

// The record of a save, every number in the byte order of the machine: magic (16 bytes), version
// (4), state (4), device and inode of the temporary file (8 each; 0 before it is made), of the
// expected identity the device, the inode, the size and the modification time (8 each), the mode
// (4) and whether it is present (4), the size of what the save writes (8), the sizes of the three
// strings (4 each) and 4 bytes that are 0, then the directory of the temporary file, its name, the
// path of the save, and the hash of all these bytes (8).
static const char SAVE_MAGIC[] = "cx save record \n";
constexpr uint64_t SAVE_MAGIC_SIZE = 16;
constexpr uint32_t SAVE_VERSION = 1;
constexpr uint64_t SAVE_RECORD_FIXED_SIZE = 104;
constexpr uint64_t SAVE_RECORD_SIZE_LIMIT =
    SAVE_RECORD_FIXED_SIZE + PATH_MAX + NAME_MAX + FILE_DOCUMENT_RECOVERY_PATH_SIZE_LIMIT + UNSAVED_RECORD_HASH_SIZE;
constexpr uint32_t SAVE_RECORD_NAME_LIMIT = 16384;

struct SaveRecordContent {
    FileSaveRecordState state;
    uint64_t temporary_device;
    uint64_t temporary_inode;
    FileIdentity expected_identity;
    uint64_t text_size;
    String directory;        // these three lead into the bytes that were parsed
    String temporary_name;
    String path;
};

void file_save_record_begin(FileSaveRecord *record, uint64_t owner_id, int32_t target_directory_descriptor, String path,
                            const FileIdentity *expected_identity) {
    *record = {};
    record->descriptor = -1;
    record->directory_descriptor = -1;
    if (owner_id == 0 || path.size > FILE_DOCUMENT_RECOVERY_PATH_SIZE_LIMIT) return;
    if (fcntl(target_directory_descriptor, F_GETPATH, record->target_directory) != 0) return;
    int32_t directory_descriptor = file_recovery_directory_open(nullptr, O_SEARCH, false);
    if (directory_descriptor < 0) return;
    for (uint32_t attempt_index = 0; attempt_index < OWNER_ATTEMPT_LIMIT && record->descriptor < 0; attempt_index += 1) {
        uint64_t id = ((uint64_t)arc4random() << 32) | arc4random();
        unsaved_name_format(owner_id, id, string_literal(SAVE_SUFFIX), record->name);
        record->descriptor =
            file_operation_open(nullptr, directory_descriptor, record->name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (record->descriptor < 0 && errno != EEXIST) break;
    }
    if (record->descriptor < 0) {
        file_descriptor_close(directory_descriptor);
        return;
    }
    record->directory_descriptor = directory_descriptor;
    record->path = path;
    record->expected_identity = *expected_identity;
}

void file_save_record_write(FileSaveRecord *record, FileSaveRecordState state, const char *temporary_name,
                            const struct stat *temporary_status, uint64_t text_size) {
    if (record->descriptor < 0) return;
    uint8_t bytes[SAVE_RECORD_SIZE_LIMIT];
    String directory = string_from_c_string(record->target_directory);
    String name = string_from_c_string(temporary_name);
    if (directory.size > PATH_MAX || name.size > NAME_MAX) return;
    uint64_t offset = 0;
    memcpy(bytes, SAVE_MAGIC, SAVE_MAGIC_SIZE);
    offset += SAVE_MAGIC_SIZE;
    bytes_put_uint32(bytes, &offset, SAVE_VERSION);
    bytes_put_uint32(bytes, &offset, (uint32_t)state);
    bytes_put_uint64(bytes, &offset, temporary_status != nullptr ? (uint64_t)temporary_status->st_dev : 0);
    bytes_put_uint64(bytes, &offset, temporary_status != nullptr ? (uint64_t)temporary_status->st_ino : 0);
    const FileIdentity *identity = &record->expected_identity;
    bytes_put_uint64(bytes, &offset, identity->device);
    bytes_put_uint64(bytes, &offset, identity->inode);
    bytes_put_uint64(bytes, &offset, identity->size);
    bytes_put_uint64(bytes, &offset, (uint64_t)identity->modified_nanoseconds);
    bytes_put_uint32(bytes, &offset, identity->mode);
    bytes_put_uint32(bytes, &offset, identity->is_present ? 1 : 0);
    bytes_put_uint64(bytes, &offset, text_size);
    bytes_put_uint32(bytes, &offset, (uint32_t)directory.size);
    bytes_put_uint32(bytes, &offset, (uint32_t)name.size);
    bytes_put_uint32(bytes, &offset, (uint32_t)record->path.size);
    bytes_put_uint32(bytes, &offset, 0);
    ASSERT(offset == SAVE_RECORD_FIXED_SIZE);
    memcpy(bytes + offset, directory.data, directory.size);
    offset += directory.size;
    memcpy(bytes + offset, name.data, name.size);
    offset += name.size;
    memcpy(bytes + offset, record->path.data, record->path.size);
    offset += record->path.size;
    bytes_put_uint64(bytes, &offset, file_check_hash_add(FILE_CHECK_HASH_START, bytes, offset));
    file_operation_write(nullptr, record->descriptor, bytes, offset, 0);
}

void file_save_record_end(FileSaveRecord *record) {
    if (record->descriptor < 0) return;
    unlinkat(record->directory_descriptor, record->name, 0);
    file_descriptor_close(record->descriptor);
    file_descriptor_close(record->directory_descriptor);
    record->descriptor = -1;
    record->directory_descriptor = -1;
}

static bool save_record_parse(const uint8_t *bytes, uint64_t size, SaveRecordContent *content) {
    if (size < SAVE_RECORD_FIXED_SIZE + UNSAVED_RECORD_HASH_SIZE) return false;
    if (memcmp(bytes, SAVE_MAGIC, SAVE_MAGIC_SIZE) != 0) return false;
    uint64_t offset = SAVE_MAGIC_SIZE;
    if (bytes_take_uint32(bytes, &offset) != SAVE_VERSION) return false;
    uint32_t state = bytes_take_uint32(bytes, &offset);
    if (state < (uint32_t)FileSaveRecordState::Intent || state > (uint32_t)FileSaveRecordState::Complete) return false;
    content->state = (FileSaveRecordState)state;
    content->temporary_device = bytes_take_uint64(bytes, &offset);
    content->temporary_inode = bytes_take_uint64(bytes, &offset);
    FileIdentity *identity = &content->expected_identity;
    *identity = {};
    identity->device = bytes_take_uint64(bytes, &offset);
    identity->inode = bytes_take_uint64(bytes, &offset);
    identity->size = bytes_take_uint64(bytes, &offset);
    identity->modified_nanoseconds = (int64_t)bytes_take_uint64(bytes, &offset);
    identity->mode = bytes_take_uint32(bytes, &offset);
    uint32_t is_present = bytes_take_uint32(bytes, &offset);
    if (is_present > 1) return false;
    identity->is_present = is_present == 1;
    content->text_size = bytes_take_uint64(bytes, &offset);
    uint64_t directory_size = bytes_take_uint32(bytes, &offset);
    uint64_t name_size = bytes_take_uint32(bytes, &offset);
    uint64_t path_size = bytes_take_uint32(bytes, &offset);
    offset += 4;
    if (directory_size == 0 || directory_size >= PATH_MAX || name_size == 0 || name_size > NAME_MAX || path_size == 0 ||
        path_size > FILE_DOCUMENT_RECOVERY_PATH_SIZE_LIMIT) {
        return false;
    }
    if (size != SAVE_RECORD_FIXED_SIZE + directory_size + name_size + path_size + UNSAVED_RECORD_HASH_SIZE) return false;
    content->directory = {bytes + offset, directory_size};
    offset += directory_size;
    content->temporary_name = {bytes + offset, name_size};
    offset += name_size;
    content->path = {bytes + offset, path_size};
    offset += path_size;
    uint64_t hash = file_check_hash_add(FILE_CHECK_HASH_START, bytes, offset);
    if (bytes_take_uint64(bytes, &offset) != hash) return false;
    // The directory and the path are absolute, the name is one of a save and nothing has a zero byte.
    String all = {content->directory.data, directory_size + name_size + path_size};
    if (memchr(all.data, 0, all.size) != nullptr) return false;
    if (content->directory.data[0] != '/' || content->path.data[0] != '/') return false;
    if (!string_starts_with(content->temporary_name, string_literal(".cx-save-")) ||
        memchr(content->temporary_name.data, '/', name_size) != nullptr) {
        return false;
    }
    return true;
}

// Removes a temporary file whose access control list, which a save hands on in step 4, may forbid
// that: the list goes first then.
static bool save_leftover_remove(int32_t directory_descriptor, const char *name) {
    if (unlinkat(directory_descriptor, name, 0) == 0) return true;
    if (file_result_from_errno(errno) != FileResult::AccessDenied) return false;
    int32_t descriptor = file_operation_open(nullptr, directory_descriptor, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0);
    if (descriptor < 0) return false;
    acl_t empty_list = acl_init(0);
    if (empty_list != nullptr) {
        acl_set_fd(descriptor, empty_list);
        acl_free(empty_list);
    }
    file_descriptor_close(descriptor);
    return unlinkat(directory_descriptor, name, 0) == 0;
}

// Makes the complete temporary file of a save the recovery file `id` of the dead owner: its
// text, as file_load reads it, for the path of the save.
static FileResult save_leftover_convert(uint64_t owner_id, uint64_t id, const SaveRecordContent *record,
                                        String temporary_path, Arena *scratch, JobControl *control) {
    FileContent content = {};
    FileResult result = file_load(temporary_path, FILE_DOCUMENT_RECOVERY_SIZE_LIMIT, &content, control);
    if (result != FileResult::Ok) return result;
    uint64_t used_size = scratch->used_size;
    Document document = {};
    if (!document_create(&document, content.text.bytes, 1, control)) {
        file_content_destroy(&content);
        return FileResult::Cancelled;
    }
    DocumentSnapshot snapshot = {};
    if (!document_snapshot_create(&snapshot, &document, scratch)) {
        result = FileResult::ArenaFull;
    } else {
        FileRecoveryOwner owner = {owner_id, -1};
        FileDocumentRecoveryRequest request = {};
        request.owner = &owner;
        request.id = id;
        request.path = record->path;
        request.expected_identity = record->expected_identity;
        request.snapshot = &snapshot;
        FileOperations operations = {};
        result = document_recovery_write_run(&operations, &request, control);
    }
    arena_rewind(scratch, used_size);
    document_destroy(&document);
    file_content_destroy(&content);
    return result;
}

FileResult file_save_recover_leftovers(Arena *arena, FileSaveLeftovers *leftovers, JobControl *control) {
    *leftovers = {};
    int32_t directory_descriptor = file_recovery_directory_open(nullptr, O_RDONLY, false);
    if (directory_descriptor < 0) return errno == ENOENT ? FileResult::Ok : file_result_from_errno(errno);
    DIR *directory = fdopendir(directory_descriptor);
    if (directory == nullptr) {
        file_descriptor_close(directory_descriptor);
        return FileResult::SystemError;
    }
    uint64_t names_size = (uint64_t)FILE_RECOVERY_DIRECTORY_ENTRY_LIMIT * sizeof(RecoveryEntryName);
    RecoveryEntryName *names = (RecoveryEntryName *)memory_reserve(names_size);
    uint32_t name_count = 0;
    FileResult result = FileResult::Ok;
    for (uint32_t entry_index = 0;; entry_index += 1) {
        if (entry_index == FILE_RECOVERY_DIRECTORY_ENTRY_LIMIT) {
            leftovers->has_more = true;
            break;
        }
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == nullptr) {
            if (errno != 0) result = FileResult::SystemError;
            break;
        }
        RecoveryEntryName *name = &names[name_count];
        name->kind = recovery_entry_kind({(const uint8_t *)entry->d_name, entry->d_namlen}, &name->owner_id);
        if (name->kind != RecoveryEntryKind::Save) continue;
        memcpy(name->name, entry->d_name, entry->d_namlen + 1u);
        name_count += 1;
    }

    uint8_t *bytes = memory_reserve(SAVE_RECORD_NAME_LIMIT);
    OwnerStateCache owner_cache = {};
    for (uint32_t name_index = 0; name_index < name_count && result == FileResult::Ok; name_index += 1) {
        const RecoveryEntryName *name = &names[name_index];
        if (job_control_is_cancel_requested(control)) {
            result = FileResult::Cancelled;
            break;
        }
        if (owner_state_cached(&owner_cache, directory_descriptor, name->owner_id) != OwnerState::Dead) continue;
        // Of two editors that start at the same time, one deals with a record.
        int32_t record_descriptor =
            file_operation_open(nullptr, directory_descriptor, name->name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_EXLOCK, 0);
        if (record_descriptor < 0) continue;
        struct stat record_status;
        if (fstat(record_descriptor, &record_status) != 0 || !S_ISREG(record_status.st_mode) ||
            record_status.st_nlink == 0) {
            file_descriptor_close(record_descriptor);
            continue;
        }
        int64_t read_size = file_operation_read(nullptr, record_descriptor, bytes, SAVE_RECORD_NAME_LIMIT, 0);
        SaveRecordContent record = {};
        bool is_record = read_size > 0 && (uint64_t)read_size == (uint64_t)record_status.st_size &&
                         save_record_parse(bytes, (uint64_t)read_size, &record);
        // What is left when the record goes: nothing of the user is in it.
        bool should_remove_record = true;
        char target_directory[PATH_MAX];
        char temporary_name[NAME_MAX + 1];
        int32_t target_descriptor = -1;
        struct stat status;
        bool has_file = false;
        if (is_record) {
            memcpy(target_directory, record.directory.data, record.directory.size);
            target_directory[record.directory.size] = 0;
            memcpy(temporary_name, record.temporary_name.data, record.temporary_name.size);
            temporary_name[record.temporary_name.size] = 0;
            target_descriptor = file_operation_open(nullptr, AT_FDCWD, target_directory, O_SEARCH | O_DIRECTORY, 0);
            has_file =
                target_descriptor >= 0 && fstatat(target_descriptor, temporary_name, &status, AT_SYMLINK_NOFOLLOW) == 0;
        }
        if (has_file) {
            bool is_temporary_file = record.state != FileSaveRecordState::Intent && S_ISREG(status.st_mode) &&
                                     (uint64_t)status.st_dev == record.temporary_device &&
                                     (uint64_t)status.st_ino == record.temporary_inode;
            if (is_temporary_file && record.state == FileSaveRecordState::Complete) {
                uint64_t id = 0;
                String name_text = string_from_c_string(name->name);
                bool has_id = hexadecimal_id_parse(string_slice(name_text, ID_DIGIT_COUNT + 1, 2 * ID_DIGIT_COUNT + 1), &id);
                uint64_t used_size = arena->used_size;
                String temporary_path = path_join(record.directory, record.temporary_name, arena);
                FileResult convert_result = FileResult::TooLarge;
                bool is_as_written = (uint64_t)status.st_size == record.text_size;
                if (temporary_path.data == nullptr || !has_id) {
                    convert_result = FileResult::ArenaFull;
                } else if (leftovers->offered_count == FILE_SAVE_LEFTOVER_OFFER_LIMIT) {
                    convert_result = FileResult::Cancelled;
                    leftovers->has_more = true;
                } else if (is_as_written && record.text_size <= FILE_DOCUMENT_RECOVERY_SIZE_LIMIT) {
                    convert_result = save_leftover_convert(name->owner_id, id, &record, temporary_path, arena, control);
                }
                if (convert_result == FileResult::Ok) {
                    leftovers->offered_count += 1;
                    save_leftover_remove(target_descriptor, temporary_name);
                    arena_rewind(arena, used_size);
                } else if (convert_result == FileResult::Cancelled || convert_result == FileResult::ArenaFull ||
                           convert_result == FileResult::NoSpace || convert_result == FileResult::TooManyOpenFiles) {
                    // A later start has another go.
                    should_remove_record = false;
                    if (job_control_is_cancel_requested(control)) result = FileResult::Cancelled;
                    arena_rewind(arena, used_size);
                } else {
                    // It is complete and cannot become a recovery file: it stays where it is.
                    leftovers->kept_count += 1;
                    if (leftovers->kept_path.data == nullptr) {
                        leftovers->kept_path = temporary_path;
                    } else {
                        arena_rewind(arena, used_size);
                    }
                }
            } else if (is_temporary_file) {
                if (save_leftover_remove(target_descriptor, temporary_name)) leftovers->removed_count += 1;
            } else if (record.state == FileSaveRecordState::Intent) {
                // Made with O_EXCL after the record said so, and killed before anything was written.
                if (S_ISREG(status.st_mode) && status.st_size == 0 && status.st_nlink == 1 &&
                    save_leftover_remove(target_descriptor, temporary_name)) {
                    leftovers->removed_count += 1;
                }
            } else if (record.state == FileSaveRecordState::Complete) {
                // After the swap of step 5 the name holds the old file, which the save was about
                // to remove: when the path holds the temporary file and the name the file the save
                // expected, the save is finished here.
                char path[PATH_MAX];
                struct stat path_status;
                FileIdentity identity = file_identity_from_status(&status);
                bool is_swapped = file_path_to_c_string(record.path, path) && stat(path, &path_status) == 0 &&
                                  (uint64_t)path_status.st_dev == record.temporary_device &&
                                  (uint64_t)path_status.st_ino == record.temporary_inode &&
                                  record.expected_identity.is_present &&
                                  file_identity_equals(&identity, &record.expected_identity);
                if (is_swapped && save_leftover_remove(target_descriptor, temporary_name)) leftovers->finished_count += 1;
            }
        }
        if (target_descriptor >= 0) file_descriptor_close(target_descriptor);
        if (should_remove_record) unlinkat(directory_descriptor, name->name, 0);
        file_descriptor_close(record_descriptor);
    }
    memory_release(bytes, SAVE_RECORD_NAME_LIMIT);
    memory_release((uint8_t *)names, names_size);
    closedir(directory);
    return result;
}
