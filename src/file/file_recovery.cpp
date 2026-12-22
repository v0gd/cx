#include "file/file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/string.h"
#include "file/file_internal.h"

static const char CONTENT_SUFFIX[] = ".content";
static const char PATH_SUFFIX[] = ".path";
static const char PARTIAL_PATH_SUFFIX[] = ".path.partial";
constexpr uint32_t RECOVERY_ID_DIGIT_COUNT = 16;
constexpr uint32_t RECOVERY_NAME_ATTEMPT_LIMIT = 16;
// A relative path is recorded behind the working directory, which is a path of its own.
constexpr uint64_t RECOVERY_PATH_RECORD_SIZE_LIMIT = 2 * PATH_MAX;

static void recovery_name_format(uint64_t id, String suffix, char *name) {
    StringBuilder builder = {(uint8_t *)name, 0, FILE_RECOVERY_NAME_CAPACITY - 1, false};
    string_builder_append_hexadecimal(&builder, id, RECOVERY_ID_DIGIT_COUNT);
    string_builder_append(&builder, suffix);
    name[builder.size] = 0;
}

// True for a name that recovery_name_format makes with this suffix, and for no other.
static bool recovery_name_parse(String name, String suffix, uint64_t *id) {
    if (name.size != RECOVERY_ID_DIGIT_COUNT + suffix.size || !string_ends_with(name, suffix)) return false;
    for (uint32_t digit_index = 0; digit_index < RECOVERY_ID_DIGIT_COUNT; digit_index += 1) {
        uint8_t digit = name.data[digit_index];
        if (!((digit >= '0' && digit <= '9') || (digit >= 'A' && digit <= 'F'))) return false;
    }
    return string_parse_hexadecimal_uint64(string_slice(name, 0, RECOVERY_ID_DIGIT_COUNT), id);
}

static bool error_is_missing_lock(int32_t error) {
    return error == ENOTSUP || error == EOPNOTSUPP;
}

// Makes the content file under a new id and locks it.
static FileResult recovery_content_create(FileOperations *operations, FileRecoveryFiles *files) {
    int32_t lock_flag = O_EXLOCK;
    for (uint32_t attempt_index = 0; attempt_index < RECOVERY_NAME_ATTEMPT_LIMIT; attempt_index += 1) {
        uint64_t id = ((uint64_t)arc4random() << 32) | arc4random();
        recovery_name_format(id, string_literal(CONTENT_SUFFIX), files->content_name);
        recovery_name_format(id, string_literal(PATH_SUFFIX), files->path_name);
        recovery_name_format(id, string_literal(PARTIAL_PATH_SUFFIX), files->partial_path_name);
        int32_t descriptor = file_operation_open(operations, files->directory_descriptor, files->content_name,
                                                 O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | lock_flag, 0600);
        if (descriptor < 0) {
            if (errno == EEXIST) continue;
            if (lock_flag == 0 || !error_is_missing_lock(errno)) return file_result_from_errno(errno);
            // A file system without locks refuses the lock after it has made the file.
            file_operation_unlink(operations, files->directory_descriptor, files->content_name);
            lock_flag = 0;
            continue;
        }
        struct stat status;
        if (file_operation_read_status(operations, descriptor, &status) != 0) {
            FileResult result = file_result_from_errno(errno);
            file_operation_unlink(operations, files->directory_descriptor, files->content_name);
            file_descriptor_close(descriptor);
            return result;
        }
        // file_recovery_list removes a content file without a path record while it holds the lock,
        // and it may have got the lock between the making of the file and the locking of it.
        if (status.st_nlink == 0) {
            file_descriptor_close(descriptor);
            continue;
        }
        files->content_descriptor = descriptor;
        return FileResult::Ok;
    }
    return FileResult::SystemError;
}

static FileResult recovery_path_record_create(FileOperations *operations, const FileRecoveryFiles *files, String path) {
    char record[RECOVERY_PATH_RECORD_SIZE_LIMIT];
    StringBuilder builder = {(uint8_t *)record, 0, sizeof(record), false};
    // The record is read by a later run, whose working directory is another.
    char working_directory[PATH_MAX];
    if (path.size > 0 && path.data[0] != '/' && getcwd(working_directory, sizeof(working_directory)) != nullptr) {
        string_builder_append(&builder, string_from_c_string(working_directory));
        if (builder.size > 0 && builder.data[builder.size - 1] != '/') string_builder_append_byte(&builder, '/');
    }
    string_builder_append(&builder, path);
    if (builder.is_truncated) return FileResult::SystemError;

    int32_t descriptor = file_operation_open(operations, files->directory_descriptor, files->partial_path_name,
                                             O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (descriptor < 0) return file_result_from_errno(errno);
    FileResult result = FileResult::Ok;
    if (file_operation_write(operations, descriptor, builder.data, builder.size, 0) != 0 ||
        file_operation_sync(operations, descriptor) != 0) {
        result = file_result_from_errno(errno);
    }
    file_descriptor_close(descriptor);
    if (result == FileResult::Ok && file_operation_rename(operations, files->directory_descriptor, files->partial_path_name,
                                                          files->path_name, 0) != 0) {
        result = file_result_from_errno(errno);
    }
    return result;
}

FileResult file_recovery_files_create(FileOperations *operations, FileRecoveryFiles *files, const EncodedText *text, String path,
                                      uint8_t *buffer, uint8_t *read_buffer, JobControl *control) {
    *files = {};
    files->directory_descriptor = -1;
    files->content_descriptor = -1;
    char directory_path[PATH_MAX];
    if (!file_recovery_directory_format(directory_path)) return FileResult::SystemError;
    files->directory_descriptor = file_operation_open_directory(operations, AT_FDCWD, directory_path, 0700);
    if (files->directory_descriptor < 0) return file_result_from_errno(errno);
    FileResult result = recovery_content_create(operations, files);
    if (result != FileResult::Ok) return result;

    if (text->size > 0 && file_operation_reserve(operations, files->content_descriptor, text->size) != 0 && errno == ENOSPC) {
        result = FileResult::NoSpace;
    }
    if (result == FileResult::Ok) {
        result = encoded_text_write(operations, text, files->content_descriptor, buffer, control, true);
    }
    if (result == FileResult::Ok && file_operation_sync(operations, files->content_descriptor) != 0) {
        result = file_result_from_errno(errno);
    }
    if (result == FileResult::Ok) {
        result = encoded_text_verify(operations, text, files->content_descriptor, buffer, read_buffer, control, true);
    }
    if (result == FileResult::Ok) result = recovery_path_record_create(operations, files, path);
    if (result == FileResult::Ok && file_operation_sync_directory(operations, files->directory_descriptor) != 0) {
        result = file_result_from_errno(errno);
    }
    if (result != FileResult::Ok) {
        file_operation_unlink(operations, files->directory_descriptor, files->content_name);
        file_operation_unlink(operations, files->directory_descriptor, files->partial_path_name);
        file_operation_unlink(operations, files->directory_descriptor, files->path_name);
    }
    return result;
}

bool file_recovery_files_remove(FileOperations *operations, FileRecoveryFiles *files) {
    if (file_operation_unlink(operations, files->directory_descriptor, files->content_name) != 0 && errno != ENOENT) return false;
    file_operation_unlink(operations, files->directory_descriptor, files->path_name);
    file_operation_sync_directory(operations, files->directory_descriptor);
    return true;
}

void file_recovery_files_close(FileRecoveryFiles *files) {
    file_descriptor_close(files->content_descriptor);
    file_descriptor_close(files->directory_descriptor);
    files->content_descriptor = -1;
    files->directory_descriptor = -1;
}

// Opens a content file and takes its lock, to learn that no rewrite is still at work on it.
// Returns -1 with `is_locked` false when the file is in use or cannot be opened, and a descriptor
// with `is_locked` false on a file system without locks.
static int32_t recovery_content_open(int32_t directory_descriptor, const char *content_name, bool *is_locked) {
    *is_locked = false;
    int32_t flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK;
    int32_t descriptor = file_operation_open(nullptr, directory_descriptor, content_name, flags | O_EXLOCK, 0);
    if (descriptor >= 0) {
        *is_locked = true;
        return descriptor;
    }
    if (!error_is_missing_lock(errno)) return -1;
    return file_operation_open(nullptr, directory_descriptor, content_name, flags, 0);
}

// Reads the path record of `id` into `record` (RECOVERY_PATH_RECORD_SIZE_LIMIT bytes). Returns its
// size, 0 when there is no usable record, or -1 with errno ENOENT when there is no record at all.
static int64_t recovery_path_record_read(int32_t directory_descriptor, uint64_t id, uint8_t *record) {
    char path_name[FILE_RECOVERY_NAME_CAPACITY];
    recovery_name_format(id, string_literal(PATH_SUFFIX), path_name);
    int32_t descriptor = file_operation_open(nullptr, directory_descriptor, path_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0);
    if (descriptor < 0) {
        if (errno == ENOENT) return -1;
        return 0;
    }
    struct stat status;
    int64_t record_size = 0;
    if (fstat(descriptor, &status) == 0 && S_ISREG(status.st_mode) && status.st_size > 0 &&
        (uint64_t)status.st_size <= RECOVERY_PATH_RECORD_SIZE_LIMIT) {
        file_descriptor_set_blocking(descriptor);
        record_size = file_operation_read(nullptr, descriptor, record, (uint64_t)status.st_size, 0);
        if (record_size != status.st_size || memchr(record, 0, (uint64_t)record_size) != nullptr) record_size = 0;
    }
    file_descriptor_close(descriptor);
    return record_size;
}

// The record of a path that an in-place rewrite which died in step b or d left behind without its
// content file cannot be offered and is removed.
static void recovery_entry_sweep(int32_t directory_descriptor, const char *entry_name) {
    String name = string_from_c_string(entry_name);
    uint64_t id;
    char other_name[FILE_RECOVERY_NAME_CAPACITY];
    struct stat status;
    if (!recovery_name_parse(name, string_literal(PATH_SUFFIX), &id) &&
        !recovery_name_parse(name, string_literal(PARTIAL_PATH_SUFFIX), &id)) {
        return;
    }
    recovery_name_format(id, string_literal(CONTENT_SUFFIX), other_name);
    if (fstatat(directory_descriptor, other_name, &status, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT) {
        unlinkat(directory_descriptor, entry_name, 0);
    }
}

bool file_recovery_content_set_aside(int32_t directory_descriptor, const char *content_name) {
    uint64_t id;
    if (!recovery_name_parse(string_from_c_string(content_name), string_literal(CONTENT_SUFFIX), &id)) return false;
    char other_name[FILE_RECOVERY_NAME_CAPACITY];
    struct stat status;
    bool is_locked;
    // The file goes only while this process holds its lock, so that no running rewrite loses it.
    int32_t content_descriptor = recovery_content_open(directory_descriptor, content_name, &is_locked);
    recovery_name_format(id, string_literal(PATH_SUFFIX), other_name);
    bool is_set_aside = false;
    if (is_locked && fstatat(directory_descriptor, other_name, &status, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT) {
        is_set_aside = file_recovery_set_aside(directory_descriptor, content_name);
        recovery_name_format(id, string_literal(PARTIAL_PATH_SUFFIX), other_name);
        if (is_set_aside) unlinkat(directory_descriptor, other_name, 0);
    }
    file_descriptor_close(content_descriptor);
    return is_set_aside;
}

FileResult file_recovery_list(uint32_t recovery_limit, Arena *arena, FileRecovery **recoveries, uint32_t *recovery_count) {
    *recoveries = nullptr;
    *recovery_count = 0;
    char directory_path[PATH_MAX];
    if (!file_recovery_directory_format(directory_path)) return FileResult::SystemError;
    int32_t directory_descriptor = file_operation_open(nullptr, AT_FDCWD, directory_path, O_RDONLY | O_DIRECTORY, 0);
    if (directory_descriptor < 0) return errno == ENOENT ? FileResult::Ok : file_result_from_errno(errno);
    DIR *directory = fdopendir(directory_descriptor);
    if (directory == nullptr) {
        file_descriptor_close(directory_descriptor);
        return FileResult::SystemError;
    }

    // The directory is read three times: to learn how many recoveries the array needs, which an
    // arena must know beforehand, to fill it, and to remove leftovers. Nothing is removed while the
    // recoveries are read, because a directory that changes under readdir() may skip entries.
    uint64_t content_count = 0;
    uint64_t id;
    for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        String name = {(const uint8_t *)entry->d_name, entry->d_namlen};
        if (recovery_name_parse(name, string_literal(CONTENT_SUFFIX), &id)) content_count += 1;
    }
    uint32_t capacity = (uint32_t)minimum<uint64_t>(content_count, recovery_limit);
    uint64_t arena_used_size = arena->used_size;
    FileRecovery *list = arena_allocate_array<FileRecovery>(arena, capacity);
    FileResult result = list == nullptr ? FileResult::ArenaFull : FileResult::Ok;

    uint32_t count = 0;
    rewinddir(directory);
    while (result == FileResult::Ok && count < capacity) {
        struct dirent *entry = readdir(directory);
        if (entry == nullptr) break;
        String name = {(const uint8_t *)entry->d_name, entry->d_namlen};
        if (!recovery_name_parse(name, string_literal(CONTENT_SUFFIX), &id)) continue;
        bool is_locked;
        int32_t content_descriptor = recovery_content_open(directory_descriptor, entry->d_name, &is_locked);
        if (content_descriptor < 0) continue;
        struct stat status;
        uint8_t record[RECOVERY_PATH_RECORD_SIZE_LIMIT];
        int64_t record_size = 0;
        if (fstat(content_descriptor, &status) == 0 && S_ISREG(status.st_mode)) {
            record_size = recovery_path_record_read(directory_descriptor, id, record);
        }
        file_descriptor_close(content_descriptor);
        if (record_size <= 0) continue;

        FileRecovery *recovery = &list[count];
        recovery->path = string_copy({record, (uint64_t)record_size}, arena);
        recovery->recovery_path = path_join(string_from_c_string(directory_path), name, arena);
        if (recovery->path.data == nullptr || recovery->recovery_path.data == nullptr) {
            result = FileResult::ArenaFull;
            break;
        }
        count += 1;
    }
    if (result == FileResult::Ok) {
        rewinddir(directory);
        for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
            recovery_entry_sweep(directory_descriptor, entry->d_name);
        }
    }
    closedir(directory);
    if (result != FileResult::Ok) {
        arena_rewind(arena, arena_used_size);
        return result;
    }
    *recoveries = list;
    *recovery_count = count;
    return FileResult::Ok;
}

void file_recovery_discard(String recovery_path) {
    char directory_path[PATH_MAX];
    if (!file_recovery_directory_format(directory_path)) return;
    // Only what file_recovery_list hands out is removed: a content file in the recovery directory.
    String directory = string_from_c_string(directory_path);
    if (!path_is_inside(directory, recovery_path) || recovery_path.size <= directory.size + 1) return;
    String name = string_slice(recovery_path, directory.size + 1, recovery_path.size);
    uint64_t id;
    if (!recovery_name_parse(name, string_literal(CONTENT_SUFFIX), &id)) return;
    char content_name[FILE_RECOVERY_NAME_CAPACITY];
    char path_name[FILE_RECOVERY_NAME_CAPACITY];
    recovery_name_format(id, string_literal(CONTENT_SUFFIX), content_name);
    recovery_name_format(id, string_literal(PATH_SUFFIX), path_name);

    int32_t directory_descriptor = file_operation_open(nullptr, AT_FDCWD, directory_path, O_RDONLY | O_DIRECTORY, 0);
    if (directory_descriptor < 0) return;
    bool is_locked;
    int32_t content_descriptor = recovery_content_open(directory_descriptor, content_name, &is_locked);
    // A content file that cannot be opened because a rewrite holds its lock is not a recovery yet.
    bool is_in_use = content_descriptor < 0 && errno == EAGAIN;
    if (!is_in_use && (unlinkat(directory_descriptor, content_name, 0) == 0 || errno == ENOENT)) {
        unlinkat(directory_descriptor, path_name, 0);
        file_operation_sync_directory(nullptr, directory_descriptor);
    }
    file_descriptor_close(content_descriptor);
    file_descriptor_close(directory_descriptor);
}
