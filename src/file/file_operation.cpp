#include "file/file_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "base/string.h"

FileFault file_fault = {};
int32_t file_fault_wait_descriptors[2] = {-1, -1};
std::atomic<uint64_t> file_fault_operation_count = {};

// pread() and pwrite() refuse more than INT_MAX bytes in one call.
constexpr uint64_t SYSTEM_TRANSFER_SIZE_LIMIT = 1ull << 30;

FileResult file_result_from_errno(int32_t error) {
    switch (error) {
    case ENOENT:
    case ENOTDIR:
        return FileResult::NotFound;
    case EACCES:
    case EPERM:
    case EROFS:
        return FileResult::AccessDenied;
    case EISDIR:
        return FileResult::IsDirectory;
    case ENOSPC:
    case EDQUOT:
        return FileResult::NoSpace;
    case EMFILE:
    case ENFILE:
        return FileResult::TooManyOpenFiles;
    default:
        return FileResult::SystemError;
    }
}

FileIdentity file_identity_from_status(const struct stat *status) {
    FileIdentity identity = {};
    identity.device = (uint64_t)(uint32_t)status->st_dev;
    identity.inode = status->st_ino;
    identity.size = (uint64_t)status->st_size;
    // Unsigned arithmetic, so that a time stamp far outside this century wraps instead of overflowing.
    identity.modified_nanoseconds =
        (int64_t)((uint64_t)status->st_mtimespec.tv_sec * 1000000000ull + (uint64_t)status->st_mtimespec.tv_nsec);
    identity.mode = status->st_mode;
    identity.is_present = true;
    return identity;
}

bool file_path_to_c_string(String path, char *c_string) {
    if (path.size == 0 || path.size >= PATH_MAX) return false;
    if (memchr(path.data, 0, path.size) != nullptr) return false;
    memcpy(c_string, path.data, path.size);
    c_string[path.size] = 0;
    return true;
}

bool file_operation_is_failing(FileOperations *operations) {
    if (operations == nullptr) return false;
    uint64_t operation_index = operations->count;
    operations->count += 1;
    if (file_fault.kind == FileFaultKind::Wait) {
        if (operation_index < file_fault.operation_index) return false;
        uint8_t byte = 0;
        ssize_t result;
        do {
            result = write(file_fault_wait_descriptors[0], &byte, 1);
        } while (result < 0 && errno == EINTR);
        do {
            result = read(file_fault_wait_descriptors[1], &byte, 1);
        } while (result < 0 && errno == EINTR);
        return false;
    }
    if (file_fault.kind == FileFaultKind::None || file_fault.operation_index != operation_index) return false;
    if (file_fault.kind == FileFaultKind::Exit) {
        kill(getpid(), SIGKILL);
        _exit(1);
    }
    errno = file_fault.kind == FileFaultKind::Unsupported ? ENOTSUP : EIO;
    return true;
}

int32_t file_operation_open(FileOperations *operations, int32_t directory_descriptor, const char *name, int32_t flags,
                            uint32_t mode) {
    if (file_operation_is_failing(operations)) return -1;
    int32_t descriptor;
    do {
        descriptor = openat(directory_descriptor, name, flags | O_CLOEXEC, (mode_t)mode);
    } while (descriptor < 0 && errno == EINTR);
    return descriptor;
}

int32_t file_operation_read_status(FileOperations *operations, int32_t descriptor, struct stat *status) {
    if (file_operation_is_failing(operations)) return -1;
    return fstat(descriptor, status);
}

int32_t file_operation_read_status_at(FileOperations *operations, int32_t directory_descriptor, const char *name,
                                      struct stat *status) {
    if (file_operation_is_failing(operations)) return -1;
    return fstatat(directory_descriptor, name, status, AT_SYMLINK_NOFOLLOW);
}

int64_t file_operation_read(FileOperations *operations, int32_t descriptor, uint8_t *bytes, uint64_t size, uint64_t offset) {
    if (file_operation_is_failing(operations)) return -1;
    uint64_t read_size = 0;
    while (read_size < size) {
        uint64_t call_size = minimum(size - read_size, SYSTEM_TRANSFER_SIZE_LIMIT);
        ssize_t result = pread(descriptor, bytes + read_size, call_size, (off_t)(offset + read_size));
        if (result < 0) {
            int32_t read_error = errno;
            if (read_error == EINTR) continue;
            // Repeated only when the flag was set, so that a descriptor that answers EAGAIN for
            // another reason does not keep this loop turning.
            if (read_error == EAGAIN && file_descriptor_set_blocking(descriptor)) continue;
            errno = read_error;
            return -1;
        }
        if (result == 0) break;
        read_size += (uint64_t)result;
    }
    return (int64_t)read_size;
}

int32_t file_operation_write(FileOperations *operations, int32_t descriptor, const uint8_t *bytes, uint64_t size,
                             uint64_t offset) {
    if (file_operation_is_failing(operations)) return -1;
    uint64_t written_size = 0;
    while (written_size < size) {
        uint64_t call_size = minimum(size - written_size, SYSTEM_TRANSFER_SIZE_LIMIT);
        ssize_t result = pwrite(descriptor, bytes + written_size, call_size, (off_t)(offset + written_size));
        if (result < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (result == 0) {
            // A write that takes nothing would be repeated forever.
            errno = EIO;
            return -1;
        }
        written_size += (uint64_t)result;
    }
    return 0;
}

int32_t file_operation_reserve(FileOperations *operations, int32_t descriptor, uint64_t size) {
    if (file_operation_is_failing(operations)) return -1;
    if (size > (uint64_t)INT64_MAX) {
        errno = ENOSPC;
        return -1;
    }
    fstore_t store = {};
    store.fst_flags = F_ALLOCATEALL;
    store.fst_posmode = F_PEOFPOSMODE;
    store.fst_length = (off_t)size;
    int32_t result;
    do {
        result = fcntl(descriptor, F_PREALLOCATE, &store);
    } while (result == -1 && errno == EINTR);
    return result == -1 ? -1 : 0;
}

int32_t file_operation_sync(FileOperations *operations, int32_t descriptor) {
    if (file_operation_is_failing(operations)) return -1;
    int32_t result;
    do {
        result = fcntl(descriptor, F_FULLFSYNC);
    } while (result == -1 && errno == EINTR);
    if (result != -1) return 0;
    if (errno != ENOTSUP && errno != ENOTTY && errno != EINVAL) return -1;

    if (file_operation_is_failing(operations)) return -1;
    do {
        result = fsync(descriptor);
    } while (result != 0 && errno == EINTR);
    return result;
}

int32_t file_operation_sync_directory(FileOperations *operations, int32_t descriptor) {
    if (file_operation_sync(operations, descriptor) == 0) return 0;
    return errno == ENOTSUP || errno == EOPNOTSUPP || errno == EINVAL ? 0 : -1;
}

int32_t file_operation_rename(FileOperations *operations, int32_t directory_descriptor, const char *from_name,
                              const char *to_name, uint32_t flags) {
    if (file_operation_is_failing(operations)) return -1;
    if (flags == 0) return renameat(directory_descriptor, from_name, directory_descriptor, to_name);
    return renameatx_np(directory_descriptor, from_name, directory_descriptor, to_name, flags);
}

int32_t file_operation_unlink(FileOperations *operations, int32_t directory_descriptor, const char *name) {
    if (file_operation_is_failing(operations)) return -1;
    return unlinkat(directory_descriptor, name, 0);
}

void file_descriptor_close(int32_t descriptor) {
    if (descriptor >= 0) close(descriptor);
}

bool file_descriptor_set_blocking(int32_t descriptor) {
    int32_t flags = fcntl(descriptor, F_GETFL);
    if (flags == -1 || (flags & O_NONBLOCK) == 0) return false;
    return fcntl(descriptor, F_SETFL, flags & ~O_NONBLOCK) == 0;
}

// Forces the directory that holds the last component of `path` to stable storage.
static int32_t file_operation_sync_parent(FileOperations *operations, int32_t directory_descriptor, char *path) {
    uint64_t separator_offset = string_find_last_byte(string_from_c_string(path), '/');
    int32_t parent_descriptor;
    if (separator_offset == INVALID_OFFSET) {
        parent_descriptor = file_operation_open(operations, directory_descriptor, ".", O_SEARCH, 0);
    } else if (separator_offset == 0) {
        parent_descriptor = file_operation_open(operations, directory_descriptor, "/", O_SEARCH, 0);
    } else {
        path[separator_offset] = 0;
        parent_descriptor = file_operation_open(operations, directory_descriptor, path, O_SEARCH, 0);
        path[separator_offset] = '/';
    }
    if (parent_descriptor < 0) return -1;
    int32_t result = file_operation_sync_directory(operations, parent_descriptor);
    int32_t error = errno;
    file_descriptor_close(parent_descriptor);
    errno = error;
    return result;
}

// Makes the directory that the first `path_size` bytes of `path` name and forces its parent to
// stable storage. Returns 0, or -1 with errno, which is EEXIST when the name is taken.
static int32_t file_operation_make_directory(FileOperations *operations, int32_t directory_descriptor, char *path,
                                             uint64_t path_size, uint32_t mode) {
    char separator = path[path_size];
    path[path_size] = 0;
    int32_t result = -1;
    if (!file_operation_is_failing(operations)) result = mkdirat(directory_descriptor, path, (mode_t)mode);
    if (result == 0) result = file_operation_sync_parent(operations, directory_descriptor, path);
    int32_t error = errno;
    path[path_size] = separator;
    errno = error;
    return result;
}

int32_t file_operation_open_directory(FileOperations *operations, int32_t directory_descriptor, char *path, uint32_t mode) {
    int32_t descriptor = file_operation_open(operations, directory_descriptor, path, O_SEARCH, 0);
    if (descriptor >= 0 || errno != ENOENT) return descriptor;

    // The path is cut shorter, one component at a time, until a directory can be made. Then the
    // directories below that one are made in turn. Nothing above the first missing one is touched.
    uint64_t path_size = strlen(path);
    uint64_t end_offset = path_size;
    while (end_offset > 0 && path[end_offset - 1] == '/') end_offset -= 1;
    for (;;) {
        if (end_offset == 0) {
            errno = ENOENT;
            return -1;
        }
        if (file_operation_make_directory(operations, directory_descriptor, path, end_offset, mode) == 0 || errno == EEXIST) break;
        if (errno != ENOENT) return -1;
        while (end_offset > 0 && path[end_offset - 1] != '/') end_offset -= 1;
        while (end_offset > 0 && path[end_offset - 1] == '/') end_offset -= 1;
    }
    for (;;) {
        while (end_offset < path_size && path[end_offset] == '/') end_offset += 1;
        if (end_offset == path_size) break;
        while (end_offset < path_size && path[end_offset] != '/') end_offset += 1;
        // A directory that somebody else made in the meantime is as good as one made here.
        if (file_operation_make_directory(operations, directory_descriptor, path, end_offset, mode) != 0 && errno != EEXIST) {
            return -1;
        }
    }
    return file_operation_open(operations, directory_descriptor, path, O_SEARCH, 0);
}

// Appends each component of `path` behind a '/', leaving out empty ones and ".".
static void path_components_append(StringBuilder *builder, String path) {
    uint64_t offset = 0;
    while (offset < path.size) {
        uint64_t end_offset = offset;
        while (end_offset < path.size && path.data[end_offset] != '/') end_offset += 1;
        String component = string_slice(path, offset, end_offset);
        if (component.size > 0 && !string_equals(component, string_literal("."))) {
            string_builder_append_byte(builder, '/');
            string_builder_append(builder, component);
        }
        offset = end_offset + 1;
    }
}

// Appends `directory` as an absolute path with single separators and none at its end, which is
// nothing at all for the root directory. A relative one is resolved against the working directory.
// False when that is unknown.
static bool absolute_directory_append(StringBuilder *builder, String directory) {
    if (directory.size == 0 || directory.data[0] != '/') {
        char working_directory[PATH_MAX];
        if (getcwd(working_directory, sizeof(working_directory)) == nullptr) return false;
        path_components_append(builder, string_from_c_string(working_directory));
    }
    path_components_append(builder, directory);
    return true;
}

// Appends the home directory of the user as absolute_directory_append does. False when it is unknown.
static bool user_home_directory_append(StringBuilder *builder) {
    const char *home = getenv("HOME");
    char record_buffer[4096];
    if (home == nullptr || home[0] == 0) {
        struct passwd record;
        struct passwd *found = nullptr;
        if (getpwuid_r(getuid(), &record, record_buffer, sizeof(record_buffer), &found) != 0 || found == nullptr) return false;
        home = found->pw_dir;
        if (home == nullptr || home[0] == 0) return false;
    }
    return absolute_directory_append(builder, string_from_c_string(home));
}

bool file_user_directory_format(UserDirectory directory, String name, char *path) {
    String override_name = {};
    String home_name = {};
    switch (directory) {
    case UserDirectory::Settings:
        override_name = string_literal("/settings");
        home_name = string_literal("/.config/cx");
        break;
    case UserDirectory::State:
        override_name = string_literal("/state");
        home_name = string_literal("/Library/Application Support/cx");
        break;
    case UserDirectory::Cache:
        override_name = string_literal("/cache");
        home_name = string_literal("/Library/Caches/cx");
        break;
    }
    if (override_name.size == 0) return false;

    // One byte less than the buffer, so that the terminating zero always fits.
    StringBuilder builder = {(uint8_t *)path, 0, PATH_MAX - 1, false};
    const char *override_path = getenv("CX_USER_DIRECTORY");
    if (override_path != nullptr && override_path[0] != 0) {
        if (!absolute_directory_append(&builder, string_from_c_string(override_path))) return false;
        string_builder_append(&builder, override_name);
    } else {
        if (!user_home_directory_append(&builder)) return false;
        string_builder_append(&builder, home_name);
    }
    if (name.size > 0) {
        string_builder_append_byte(&builder, '/');
        string_builder_append(&builder, name);
    }
    if (builder.is_truncated) return false;
    path[builder.size] = 0;
    return true;
}
