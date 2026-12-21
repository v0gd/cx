#include "file/file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base/string.h"
#include "file/file_internal.h"

bool file_fault_is_clone_refused = false;
int64_t file_fault_time_advance_seconds = 0;

static const char PRIVATE_COPY_NAME_PREFIX[] = "load-";
constexpr uint32_t PRIVATE_COPY_NAME_DIGIT_COUNT = 16;
constexpr uint32_t PRIVATE_COPY_NAME_ATTEMPT_LIMIT = 16;
constexpr uint64_t PRIVATE_COPY_NAME_CAPACITY = 32;
// How many leftovers are removed between two passes over the cache directory.
constexpr uint32_t PRIVATE_COPY_LEFTOVER_NAME_CAPACITY = 256;

FileResult file_identity_read(String path, FileIdentity *identity) {
    *identity = {};
    char c_string[PATH_MAX];
    if (!file_path_to_c_string(path, c_string)) return FileResult::Ok;
    struct stat status;
    if (stat(c_string, &status) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) return FileResult::Ok;
        return file_result_from_errno(errno);
    }
    *identity = file_identity_from_status(&status);
    return FileResult::Ok;
}

bool file_identity_equals(const FileIdentity *a, const FileIdentity *b) {
    if (a->is_present != b->is_present) return false;
    if (!a->is_present) return true;
    return a->device == b->device && a->inode == b->inode && a->size == b->size &&
           a->modified_nanoseconds == b->modified_nanoseconds;
}

// The bytes of a file as one attempt of file_load got them.
struct LoadedBytes {
    uint8_t *memory;
    uint64_t memory_size;   // what memory_reserve or mmap was asked for
    uint64_t size;
    bool is_mapped;
};

static void loaded_bytes_release(LoadedBytes *loaded) {
    if (loaded->is_mapped) {
        munmap(loaded->memory, loaded->memory_size);
    } else {
        memory_release(loaded->memory, loaded->memory_size);
    }
    *loaded = {};
}

static FileResult load_into_memory(int32_t descriptor, uint64_t size, LoadedBytes *loaded, JobControl *control) {
    loaded->memory = memory_reserve(size);
    loaded->memory_size = size;
    while (loaded->size < size) {
        if (job_control_is_cancel_requested(control)) return FileResult::Cancelled;
        uint64_t transfer_size = minimum(size - loaded->size, FILE_TRANSFER_SIZE);
        int64_t read_size = file_operation_read(nullptr, descriptor, loaded->memory + loaded->size, transfer_size, loaded->size);
        if (read_size < 0) return file_result_from_errno(errno);
        loaded->size += (uint64_t)read_size;
        job_control_add_done_size(control, (uint64_t)read_size);
        if ((uint64_t)read_size < transfer_size) break;
    }
    return FileResult::Ok;
}

static void private_copy_name_format(char *name) {
    StringBuilder builder = {(uint8_t *)name, 0, PRIVATE_COPY_NAME_CAPACITY - 1, false};
    string_builder_append(&builder, string_literal(PRIVATE_COPY_NAME_PREFIX));
    string_builder_append_hexadecimal(&builder, ((uint64_t)arc4random() << 32) | arc4random(),
                                      PRIVATE_COPY_NAME_DIGIT_COUNT);
    name[builder.size] = 0;
}

// True for a name that private_copy_name_format makes, and for no other.
static bool private_copy_name_is_valid(String name) {
    String prefix = string_literal(PRIVATE_COPY_NAME_PREFIX);
    if (name.size != prefix.size + PRIVATE_COPY_NAME_DIGIT_COUNT || !string_starts_with(name, prefix)) return false;
    for (uint64_t offset = prefix.size; offset < name.size; offset += 1) {
        uint8_t digit = name.data[offset];
        if (!((digit >= '0' && digit <= '9') || (digit >= 'A' && digit <= 'F'))) return false;
    }
    return true;
}

// A clone has the flags of the file it was made from, and some of them forbid unlinking it.
static void private_copy_clear_flags(int32_t cache_descriptor, const char *name, const struct stat *status) {
    uint32_t kept_flags = status->st_flags & ~(uint32_t)(UF_IMMUTABLE | UF_APPEND);
    if (kept_flags == status->st_flags) return;
    struct attrlist attributes = {};
    attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
    attributes.commonattr = ATTR_CMN_FLAGS;
    setattrlistat(cache_descriptor, name, &attributes, &kept_flags, sizeof(kept_flags), FSOPT_NOFOLLOW);
}

// Clones the file behind `descriptor` into the cache directory, opens the clone and unlinks it.
// Returns the descriptor of the clone, or -1 when the file cannot be cloned there.
static int32_t private_copy_clone(int32_t descriptor, int32_t cache_descriptor) {
    char name[PRIVATE_COPY_NAME_CAPACITY];
    bool is_cloned = false;
    for (uint32_t attempt_index = 0; attempt_index < PRIVATE_COPY_NAME_ATTEMPT_LIMIT && !is_cloned; attempt_index += 1) {
        private_copy_name_format(name);
        is_cloned = fclonefileat(descriptor, cache_descriptor, name, CLONE_NOOWNERCOPY) == 0;
        if (!is_cloned && errno != EEXIST) return -1;
    }
    if (!is_cloned) return -1;

    // A clone has the permission bits and the flags of the file it was made from. Flags can stand
    // in the way of unlinking it, and the bits in the way of opening it.
    int32_t clone_descriptor = -1;
    struct stat status;
    if (fstatat(cache_descriptor, name, &status, AT_SYMLINK_NOFOLLOW) == 0) {
        private_copy_clear_flags(cache_descriptor, name, &status);
        if ((status.st_mode & 07777) != 0600) fchmodat(cache_descriptor, name, 0600, 0);
        clone_descriptor = file_operation_open(nullptr, cache_descriptor, name, O_RDONLY | O_NOFOLLOW, 0);
    }
    // A clone that stays behind could be changed under the mapping, so it is not used.
    if (unlinkat(cache_descriptor, name, 0) != 0) {
        file_descriptor_close(clone_descriptor);
        return -1;
    }
    return clone_descriptor;
}

// Copies at most `size` bytes of the file behind `descriptor` into a new file in the cache
// directory that is unlinked before the first byte is written.
static FileResult private_copy_fill(int32_t descriptor, uint64_t size, int32_t cache_descriptor, int32_t *copy_descriptor,
                                    JobControl *control) {
    char name[PRIVATE_COPY_NAME_CAPACITY];
    int32_t copy = -1;
    for (uint32_t attempt_index = 0; attempt_index < PRIVATE_COPY_NAME_ATTEMPT_LIMIT && copy < 0; attempt_index += 1) {
        private_copy_name_format(name);
        copy = file_operation_open(nullptr, cache_descriptor, name, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (copy < 0 && errno != EEXIST) return file_result_from_errno(errno);
    }
    if (copy < 0) return FileResult::SystemError;
    if (unlinkat(cache_descriptor, name, 0) != 0) {
        FileResult result = file_result_from_errno(errno);
        file_descriptor_close(copy);
        return result;
    }

    FileResult result = FileResult::Ok;
    if (file_operation_reserve(nullptr, copy, size) != 0 && errno == ENOSPC) result = FileResult::NoSpace;
    uint8_t *buffer = memory_reserve(FILE_TRANSFER_SIZE);
    uint64_t offset = 0;
    while (result == FileResult::Ok && offset < size) {
        if (job_control_is_cancel_requested(control)) {
            result = FileResult::Cancelled;
            break;
        }
        uint64_t transfer_size = minimum(size - offset, FILE_TRANSFER_SIZE);
        int64_t read_size = file_operation_read(nullptr, descriptor, buffer, transfer_size, offset);
        if (read_size < 0 || file_operation_write(nullptr, copy, buffer, (uint64_t)read_size, offset) != 0) {
            result = file_result_from_errno(errno);
            break;
        }
        offset += (uint64_t)read_size;
        job_control_add_done_size(control, (uint64_t)read_size);
        if ((uint64_t)read_size < transfer_size) break;
    }
    memory_release(buffer, FILE_TRANSFER_SIZE);
    if (result != FileResult::Ok) {
        file_descriptor_close(copy);
        return result;
    }
    *copy_descriptor = copy;
    return FileResult::Ok;
}

// Reads a clone once from start to end. A mapping that finds its pages in memory is read five
// times as fast as one that has to fault each of them in from storage, and a clone that cannot be
// read says so here as an error instead of later as a fault.
static FileResult private_copy_read_ahead(int32_t copy_descriptor, uint64_t size, JobControl *control) {
    uint8_t *buffer = memory_reserve(FILE_TRANSFER_SIZE);
    FileResult result = FileResult::Ok;
    uint64_t offset = 0;
    while (offset < size) {
        if (job_control_is_cancel_requested(control)) {
            result = FileResult::Cancelled;
            break;
        }
        int64_t read_size = file_operation_read(nullptr, copy_descriptor, buffer, minimum(size - offset, FILE_TRANSFER_SIZE), offset);
        if (read_size < 0) {
            result = file_result_from_errno(errno);
            break;
        }
        if (read_size == 0) break;
        offset += (uint64_t)read_size;
        job_control_add_done_size(control, (uint64_t)read_size);
    }
    memory_release(buffer, FILE_TRANSFER_SIZE);
    return result;
}

static FileResult load_private_copy(int32_t descriptor, uint64_t size, LoadedBytes *loaded, JobControl *control) {
    char cache_path[PATH_MAX];
    if (!file_user_directory_format(UserDirectory::Cache, {}, cache_path)) return FileResult::SystemError;
    int32_t cache_descriptor = file_operation_open_directory(nullptr, AT_FDCWD, cache_path, 0700);
    if (cache_descriptor < 0) return file_result_from_errno(errno);

    FileResult result = FileResult::Ok;
    int32_t copy_descriptor = file_fault_is_clone_refused ? -1 : private_copy_clone(descriptor, cache_descriptor);
    bool is_clone = copy_descriptor >= 0;
    if (!is_clone) result = private_copy_fill(descriptor, size, cache_descriptor, &copy_descriptor, control);
    file_descriptor_close(cache_descriptor);
    if (result != FileResult::Ok) return result;

    struct stat status;
    if (fstat(copy_descriptor, &status) != 0) result = file_result_from_errno(errno);
    uint64_t copy_size = result == FileResult::Ok ? (uint64_t)status.st_size : 0;
    if (result == FileResult::Ok && is_clone) result = private_copy_read_ahead(copy_descriptor, copy_size, control);
    if (result == FileResult::Ok && copy_size == 0) loaded->memory = memory_reserve(0);
    if (result == FileResult::Ok && copy_size > 0) {
        void *memory = mmap(nullptr, copy_size, PROT_READ, MAP_PRIVATE, copy_descriptor, 0);
        if (memory == MAP_FAILED) {
            result = file_result_from_errno(errno);
        } else {
            loaded->memory = (uint8_t *)memory;
            loaded->memory_size = copy_size;
            loaded->size = copy_size;
            loaded->is_mapped = true;
        }
    }
    file_descriptor_close(copy_descriptor);
    return result;
}

// Turns the bytes of the file into the text of `content`. Converted text gets memory of its own,
// which replaces the memory in `loaded`.
static FileResult load_decode(LoadedBytes *loaded, FileContent *content, JobControl *control) {
    String file_bytes = {loaded->memory, loaded->size};
    FileTextFormat format;
    FileResult result = file_text_detect(file_bytes, &format, control);
    if (result != FileResult::Ok) return result;

    if (format.encoding != FileEncoding::Utf8) {
        uint8_t *converted = memory_reserve(format.converted_size);
        bool is_identical = false;
        result = file_text_convert(file_bytes, &format, converted, control, &is_identical);
        if (result != FileResult::Ok || !is_identical) memory_release(converted, format.converted_size);
        if (result != FileResult::Ok) return result;
        if (is_identical) {
            loaded_bytes_release(loaded);
            loaded->memory = converted;
            loaded->memory_size = format.converted_size;
            loaded->size = format.converted_size;
            content->text.bytes = {converted, format.converted_size};
            content->text.encoding = format.encoding;
            content->text.has_byte_order_mark = true;
        } else {
            format = {};
            format.is_unconverted = true;
        }
    }
    if (format.encoding == FileEncoding::Utf8) file_text_keep(&content->text, file_bytes, &format);

    result = file_text_scan(&content->text, control);
    if (result != FileResult::Ok) return result;
    if (!loaded->is_mapped) {
        memory_set_writable(loaded->memory, memory_round_up_to_page(maximum<uint64_t>(loaded->memory_size, 1)), false);
    }
    return FileResult::Ok;
}

FileResult file_load(String path, uint64_t size_limit, FileContent *content, JobControl *control) {
    *content = {};
    char c_string[PATH_MAX];
    if (!file_path_to_c_string(path, c_string)) return FileResult::NotFound;
    if (job_control_is_cancel_requested(control)) return FileResult::Cancelled;
    // Without O_NONBLOCK, opening a pipe that nobody writes to would never return.
    int32_t descriptor = file_operation_open(nullptr, AT_FDCWD, c_string, O_RDONLY | O_NONBLOCK, 0);
    if (descriptor < 0) return file_result_from_errno(errno);

    LoadedBytes loaded = {};
    FileIdentity identity = {};
    FileResult result = FileResult::Ok;
    for (uint32_t attempt_index = 0; attempt_index < FILE_LOAD_ATTEMPT_LIMIT; attempt_index += 1) {
        loaded_bytes_release(&loaded);
        if (control != nullptr) control->done_size.store(0, std::memory_order_relaxed);

        struct stat status;
        if (fstat(descriptor, &status) != 0) {
            result = file_result_from_errno(errno);
            break;
        }
        if (!S_ISREG(status.st_mode)) {
            result = S_ISDIR(status.st_mode) ? FileResult::IsDirectory : FileResult::NotRegularFile;
            break;
        }
        file_descriptor_set_blocking(descriptor);
        identity = file_identity_from_status(&status);
        if (identity.size > size_limit) {
            result = FileResult::TooLarge;
            break;
        }
        job_control_set_total_size(control, identity.size);
        result = identity.size <= FILE_MEMORY_LOAD_SIZE_LIMIT ? load_into_memory(descriptor, identity.size, &loaded, control)
                                                              : load_private_copy(descriptor, identity.size, &loaded, control);
        if (result != FileResult::Ok) break;

        if (fstat(descriptor, &status) != 0) {
            result = file_result_from_errno(errno);
            break;
        }
        FileIdentity identity_after = file_identity_from_status(&status);
        if (file_identity_equals(&identity, &identity_after) && loaded.size == identity.size) break;
    }
    file_descriptor_close(descriptor);

    if (result == FileResult::Ok && loaded.size > size_limit) result = FileResult::TooLarge;
    if (result == FileResult::Ok) result = load_decode(&loaded, content, control);
    if (result != FileResult::Ok) {
        loaded_bytes_release(&loaded);
        *content = {};
        return result;
    }
    content->memory = loaded.memory;
    content->memory_size = loaded.memory_size;
    content->is_mapped = loaded.is_mapped;
    content->identity = identity;
    content->is_read_only = faccessat(AT_FDCWD, c_string, W_OK, AT_EACCESS) != 0 &&
                            file_result_from_errno(errno) == FileResult::AccessDenied;
    return FileResult::Ok;
}

void file_content_destroy(FileContent *content) {
    if (content->is_mapped) {
        munmap(content->memory, content->memory_size);
    } else {
        memory_release(content->memory, content->memory_size);
    }
    *content = {};
}

static bool private_copy_leftover_remove(int32_t cache_descriptor, const char *name) {
    if (unlinkat(cache_descriptor, name, 0) == 0 || errno == ENOENT) return true;
    int32_t unlink_error = errno;
    struct stat status;
    if (unlink_error == EPERM && fstatat(cache_descriptor, name, &status, AT_SYMLINK_NOFOLLOW) == 0) {
        private_copy_clear_flags(cache_descriptor, name, &status);
        if (unlinkat(cache_descriptor, name, 0) == 0 || errno == ENOENT) return true;
        unlink_error = errno;
    }
    errno = unlink_error;
    return false;
}

FileResult file_private_copy_remove_leftovers(JobControl *control) {
    char cache_path[PATH_MAX];
    if (!file_user_directory_format(UserDirectory::Cache, {}, cache_path)) return FileResult::SystemError;
    int32_t cache_descriptor = file_operation_open(nullptr, AT_FDCWD, cache_path, O_RDONLY | O_DIRECTORY, 0);
    if (cache_descriptor < 0) return errno == ENOENT ? FileResult::Ok : file_result_from_errno(errno);
    DIR *directory = fdopendir(cache_descriptor);
    if (directory == nullptr) {
        file_descriptor_close(cache_descriptor);
        return FileResult::SystemError;
    }
    struct timespec now = {};
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t now_seconds = (int64_t)now.tv_sec + file_fault_time_advance_seconds;

    // Nothing is removed while the directory is read, because a directory that changes under
    // readdir() may skip entries: each pass collects names, which are removed after it.
    char names[PRIVATE_COPY_LEFTOVER_NAME_CAPACITY][PRIVATE_COPY_NAME_CAPACITY];
    FileResult result = FileResult::Ok;
    FileResult remove_result = FileResult::Ok;
    for (;;) {
        uint32_t name_count = 0;
        rewinddir(directory);
        while (name_count < PRIVATE_COPY_LEFTOVER_NAME_CAPACITY) {
            if (job_control_is_cancel_requested(control)) {
                result = FileResult::Cancelled;
                break;
            }
            errno = 0;
            struct dirent *entry = readdir(directory);
            if (entry == nullptr) {
                if (errno != 0) result = FileResult::SystemError;
                break;
            }
            if (!private_copy_name_is_valid({(const uint8_t *)entry->d_name, entry->d_namlen})) continue;
            struct stat status;
            if (fstatat(cache_descriptor, entry->d_name, &status, AT_SYMLINK_NOFOLLOW) != 0) continue;
            if (!S_ISREG(status.st_mode)) continue;
            if (now_seconds - (int64_t)status.st_ctimespec.tv_sec <= FILE_PRIVATE_COPY_LEFTOVER_AGE_SECONDS) continue;
            memcpy(names[name_count], entry->d_name, entry->d_namlen + 1u);
            name_count += 1;
        }
        if (result != FileResult::Ok) break;

        uint32_t removed_count = 0;
        for (uint32_t name_index = 0; name_index < name_count; name_index += 1) {
            if (private_copy_leftover_remove(cache_descriptor, names[name_index])) {
                removed_count += 1;
            } else if (remove_result == FileResult::Ok) {
                remove_result = file_result_from_errno(errno);
            }
        }
        // A pass that was cut short goes on behind what it removed; one that removed nothing would
        // collect the same names again.
        if (name_count < PRIVATE_COPY_LEFTOVER_NAME_CAPACITY || removed_count == 0) break;
    }
    closedir(directory);
    return result != FileResult::Ok ? result : remove_result;
}

FileResult file_read_all(String path, uint64_t size_limit, Arena *arena, String *content) {
    *content = {};
    char c_string[PATH_MAX];
    if (!file_path_to_c_string(path, c_string)) return FileResult::NotFound;
    int32_t descriptor = file_operation_open(nullptr, AT_FDCWD, c_string, O_RDONLY | O_NONBLOCK, 0);
    if (descriptor < 0) return file_result_from_errno(errno);

    FileResult result = FileResult::Ok;
    struct stat status;
    if (fstat(descriptor, &status) != 0) {
        result = file_result_from_errno(errno);
    } else if (!S_ISREG(status.st_mode)) {
        result = S_ISDIR(status.st_mode) ? FileResult::IsDirectory : FileResult::NotRegularFile;
    } else if ((uint64_t)status.st_size > size_limit) {
        result = FileResult::TooLarge;
    } else {
        file_descriptor_set_blocking(descriptor);
        uint64_t size = (uint64_t)status.st_size;
        uint64_t arena_used_size = arena->used_size;
        // One byte more than the file, so that the content also ends where a C string ends.
        uint8_t *bytes = arena_allocate(arena, size + 1, 1);
        int64_t read_size = bytes == nullptr ? 0 : file_operation_read(nullptr, descriptor, bytes, size, 0);
        if (bytes == nullptr) {
            result = FileResult::ArenaFull;
        } else if (read_size < 0) {
            result = file_result_from_errno(errno);
            arena_rewind(arena, arena_used_size);
        } else {
            *content = {bytes, (uint64_t)read_size};
        }
    }
    file_descriptor_close(descriptor);
    return result;
}

// What directory_list keeps of one entry while it reads the directory: the address of the record
// before it, the kind, whether it is a symbolic link, and the name with a terminating zero.
constexpr uint64_t DIRECTORY_RECORD_KIND_OFFSET = sizeof(uint8_t *);
constexpr uint64_t DIRECTORY_RECORD_LINK_OFFSET = DIRECTORY_RECORD_KIND_OFFSET + 1;
constexpr uint64_t DIRECTORY_RECORD_NAME_OFFSET = DIRECTORY_RECORD_LINK_OFFSET + 1;

static DirectoryEntryKind directory_entry_kind_from_mode(uint32_t mode) {
    if (S_ISREG(mode)) return DirectoryEntryKind::File;
    if (S_ISDIR(mode)) return DirectoryEntryKind::Directory;
    return DirectoryEntryKind::Other;
}

static bool directory_name_is_listed(const struct dirent *entry) {
    return strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0;
}

FileResult directory_list(String path, uint32_t entry_limit, Arena *arena, DirectoryEntry **entries, uint32_t *entry_count,
                          bool *is_truncated) {
    *entries = nullptr;
    *entry_count = 0;
    *is_truncated = false;
    char c_string[PATH_MAX];
    if (!file_path_to_c_string(path, c_string)) return FileResult::NotFound;
    int32_t descriptor = file_operation_open(nullptr, AT_FDCWD, c_string, O_RDONLY | O_DIRECTORY, 0);
    if (descriptor < 0) return file_result_from_errno(errno);
    DIR *directory = fdopendir(descriptor);
    if (directory == nullptr) {
        file_descriptor_close(descriptor);
        return FileResult::SystemError;
    }

    // The directory is read once, so that it cannot grow between a pass that counts and one that
    // fills. An arena must know the size of the array beforehand, so each entry first goes into a
    // record of its own that points to the one before it, and the array is made from the records.
    uint64_t arena_used_size = arena->used_size;
    FileResult result = FileResult::Ok;
    uint8_t *last_record = nullptr;
    uint32_t count = 0;
    while (result == FileResult::Ok) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == nullptr) {
            if (errno != 0) result = FileResult::SystemError;
            break;
        }
        if (!directory_name_is_listed(entry)) continue;
        if (count == entry_limit) {
            *is_truncated = true;
            break;
        }
        struct stat status;
        DirectoryEntryKind kind = DirectoryEntryKind::Other;
        bool is_symbolic_link = entry->d_type == DT_LNK;
        if (entry->d_type == DT_REG) {
            kind = DirectoryEntryKind::File;
        } else if (entry->d_type == DT_DIR) {
            kind = DirectoryEntryKind::Directory;
        } else if (entry->d_type == DT_UNKNOWN && fstatat(descriptor, entry->d_name, &status, AT_SYMLINK_NOFOLLOW) == 0) {
            kind = directory_entry_kind_from_mode(status.st_mode);
            is_symbolic_link = S_ISLNK(status.st_mode);
        }
        if (is_symbolic_link) {
            bool has_target = fstatat(descriptor, entry->d_name, &status, 0) == 0;
            kind = has_target ? directory_entry_kind_from_mode(status.st_mode) : DirectoryEntryKind::Other;
        }
        uint8_t *record = arena_allocate(arena, DIRECTORY_RECORD_NAME_OFFSET + entry->d_namlen + 1u, 1);
        if (record == nullptr) {
            result = FileResult::ArenaFull;
            break;
        }
        memcpy(record, &last_record, sizeof(last_record));
        record[DIRECTORY_RECORD_KIND_OFFSET] = (uint8_t)kind;
        record[DIRECTORY_RECORD_LINK_OFFSET] = is_symbolic_link ? 1 : 0;
        memcpy(record + DIRECTORY_RECORD_NAME_OFFSET, entry->d_name, entry->d_namlen);
        last_record = record;
        count += 1;
    }
    closedir(directory);
    DirectoryEntry *list = nullptr;
    if (result == FileResult::Ok) {
        list = arena_allocate_array<DirectoryEntry>(arena, count);
        if (list == nullptr) result = FileResult::ArenaFull;
    }
    if (result != FileResult::Ok) {
        arena_rewind(arena, arena_used_size);
        *is_truncated = false;
        return result;
    }
    uint8_t *record = last_record;
    for (uint32_t index = count; index > 0; index -= 1) {
        DirectoryEntry *listed = &list[index - 1];
        listed->name = string_from_c_string((const char *)record + DIRECTORY_RECORD_NAME_OFFSET);
        listed->kind = (DirectoryEntryKind)record[DIRECTORY_RECORD_KIND_OFFSET];
        listed->is_symbolic_link = record[DIRECTORY_RECORD_LINK_OFFSET] != 0;
        uint8_t *previous_record;
        memcpy(&previous_record, record, sizeof(previous_record));
        record = previous_record;
    }
    *entries = list;
    *entry_count = count;
    return FileResult::Ok;
}

FileResult file_path_resolve(String path, Arena *arena, String *resolved_path) {
    *resolved_path = {};
    char c_string[PATH_MAX];
    if (!file_path_to_c_string(path, c_string)) return FileResult::NotFound;
    char resolved[PATH_MAX];
    if (realpath(c_string, resolved) == nullptr) return file_result_from_errno(errno);
    String copy = string_copy(string_from_c_string(resolved), arena);
    if (copy.data == nullptr) return FileResult::ArenaFull;
    *resolved_path = copy;
    return FileResult::Ok;
}

FileResult user_directory_path(UserDirectory directory, Arena *arena, String *path) {
    *path = {};
    char c_string[PATH_MAX];
    if (!file_user_directory_format(directory, {}, c_string)) return FileResult::SystemError;
    int32_t descriptor = file_operation_open_directory(nullptr, AT_FDCWD, c_string, 0700);
    if (descriptor < 0) return file_result_from_errno(errno);
    file_descriptor_close(descriptor);
    String copy = string_copy(string_from_c_string(c_string), arena);
    if (copy.data == nullptr) return FileResult::ArenaFull;
    *path = copy;
    return FileResult::Ok;
}
