#include "git/git_file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base/string.h"

constexpr int64_t GIT_FILE_RACY_NANOSECONDS = 3000000000;

std::atomic<uint64_t> git_system_call_count;
std::atomic<uint64_t> git_pread_call_count;

static void git_system_call_count_add() {
    git_system_call_count.fetch_add(1, std::memory_order_relaxed);
}

void git_path_buffer_set(GitPathBuffer *path, String text) {
    path->size = 0;
    path->is_invalid = false;
    path->bytes[0] = 0;
    git_path_buffer_append(path, text);
}

void git_path_buffer_append(GitPathBuffer *path, String text) {
    if (path->is_invalid) return;
    if (text.size >= GIT_PATH_SIZE_LIMIT - path->size || string_find_byte(text, 0, 0) != INVALID_OFFSET) {
        path->is_invalid = true;
        return;
    }
    if (text.size > 0) memcpy(path->bytes + path->size, text.data, text.size);
    path->size += text.size;
    path->bytes[path->size] = 0;
}

void git_path_buffer_append_component(GitPathBuffer *path, String name) {
    if (path->size > 0 && path->bytes[path->size - 1] != '/') git_path_buffer_append(path, string_literal("/"));
    git_path_buffer_append(path, name);
}

String git_path_buffer_string(const GitPathBuffer *path) {
    return String{path->bytes, path->size};
}

static GitResult git_result_from_errno(int32_t error) {
    if (error == ENOENT || error == ENOTDIR || error == ENAMETOOLONG) return GitResult::NotFound;
    return GitResult::SystemError;
}

static void git_file_status_set(GitFileStatus *status, const struct stat *system_status) {
    status->device = (uint64_t)system_status->st_dev;
    status->inode = (uint64_t)system_status->st_ino;
    status->size = system_status->st_size < 0 ? 0 : (uint64_t)system_status->st_size;
    // A time outside the 292 years around 1970 that fit becomes the nearest time that fits.
    int64_t modified_nanoseconds = 0;
    if (__builtin_mul_overflow((int64_t)system_status->st_mtimespec.tv_sec, (int64_t)1000000000, &modified_nanoseconds) ||
        __builtin_add_overflow(modified_nanoseconds, (int64_t)system_status->st_mtimespec.tv_nsec, &modified_nanoseconds)) {
        modified_nanoseconds = system_status->st_mtimespec.tv_sec < 0 ? INT64_MIN : INT64_MAX;
    }
    status->modified_nanoseconds = modified_nanoseconds;
    status->is_regular_file = S_ISREG(system_status->st_mode);
    status->is_directory = S_ISDIR(system_status->st_mode);
}

uint64_t git_file_status_fingerprint(const GitFileStatus *status) {
    uint64_t values[4] = {status->device, status->inode, status->size, (uint64_t)status->modified_nanoseconds};
    uint64_t fingerprint = hash_bytes((const uint8_t *)values, sizeof(values));
    return fingerprint == 0 ? 1 : fingerprint;
}

bool git_file_time_is_racy(int64_t modified_nanoseconds) {
    if (modified_nanoseconds % 1000000 != 0) return false;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t now_nanoseconds = (int64_t)now.tv_sec * 1000000000 + (int64_t)now.tv_nsec;
    return modified_nanoseconds > now_nanoseconds - GIT_FILE_RACY_NANOSECONDS;
}

GitResult git_file_read_status(const GitPathBuffer *path, GitFileStatus *status) {
    *status = {};
    if (path->is_invalid) return GitResult::NotFound;
    struct stat system_status;
    git_system_call_count_add();
    if (stat((const char *)path->bytes, &system_status) != 0) return git_result_from_errno(errno);
    git_file_status_set(status, &system_status);
    return GitResult::Ok;
}

static GitResult git_file_open_with_flags(const GitPathBuffer *path, int32_t flags, int32_t *descriptor, int32_t *error) {
    *descriptor = -1;
    *error = ENOENT;
    if (path->is_invalid) return GitResult::NotFound;
    for (;;) {
        git_system_call_count_add();
        int32_t opened = open((const char *)path->bytes, O_RDONLY | O_CLOEXEC | O_NONBLOCK | flags);
        if (opened >= 0) {
            *descriptor = opened;
            *error = 0;
            return GitResult::Ok;
        }
        if (errno == EINTR) continue;
        *error = errno;
        return git_result_from_errno(errno);
    }
}

GitResult git_file_open(const GitPathBuffer *path, int32_t *descriptor) {
    int32_t error;
    return git_file_open_with_flags(path, 0, descriptor, &error);
}

void git_file_close(int32_t descriptor) {
    if (descriptor < 0) return;
    git_system_call_count_add();
    close(descriptor);
}

GitResult git_file_read_descriptor_status(int32_t descriptor, GitFileStatus *status) {
    *status = {};
    struct stat system_status;
    git_system_call_count_add();
    if (fstat(descriptor, &system_status) != 0) return GitResult::SystemError;
    git_file_status_set(status, &system_status);
    return GitResult::Ok;
}

GitResult git_file_read_at(int32_t descriptor, uint64_t offset, uint8_t *buffer, uint64_t size, uint64_t *read_size) {
    *read_size = 0;
    // An offset beyond what off_t can express lies behind the end of every file.
    if (offset > (uint64_t)INT64_MAX || size > (uint64_t)INT64_MAX - offset) return GitResult::Ok;
    while (*read_size < size) {
        git_system_call_count_add();
        git_pread_call_count.fetch_add(1, std::memory_order_relaxed);
        ssize_t result = pread(descriptor, buffer + *read_size, size - *read_size, (off_t)(offset + *read_size));
        if (result < 0) {
            if (errno == EINTR) continue;
            return GitResult::SystemError;
        }
        if (result == 0) break;
        *read_size += (uint64_t)result;
    }
    return GitResult::Ok;
}

GitResult git_file_read_all(const GitPathBuffer *path, uint64_t size_limit, Arena *arena, String *content,
                            GitFileStatus *status) {
    *content = {};
    GitFileStatus local_status;
    if (status == nullptr) status = &local_status;
    *status = {};
    int32_t descriptor;
    GitResult result = git_file_open(path, &descriptor);
    if (result != GitResult::Ok) return result;
    result = git_file_read_descriptor_status(descriptor, status);
    if (result == GitResult::Ok && !status->is_regular_file) result = GitResult::Corrupt;
    if (result == GitResult::Ok && status->size > size_limit) result = GitResult::TooLarge;
    if (result == GitResult::Ok) {
        uint8_t *data = arena_allocate(arena, status->size, 1);
        if (data == nullptr) {
            result = GitResult::ArenaFull;
        } else {
            uint64_t read_size = 0;
            result = git_file_read_at(descriptor, 0, data, status->size, &read_size);
            if (result == GitResult::Ok) *content = String{data, read_size};
        }
    }
    git_file_close(descriptor);
    return result;
}

GitResult git_file_read_first_line(const GitPathBuffer *path, bool should_follow_symbolic_link, uint8_t *buffer,
                                   uint64_t capacity, uint64_t *size, bool *is_symbolic_link) {
    *size = 0;
    *is_symbolic_link = false;
    int32_t descriptor;
    int32_t error;
    GitResult result = git_file_open_with_flags(path, should_follow_symbolic_link ? 0 : O_NOFOLLOW, &descriptor, &error);
    if (result != GitResult::Ok) {
        if (error != ELOOP || should_follow_symbolic_link) return result;
        git_system_call_count_add();
        ssize_t link_size = readlink((const char *)path->bytes, (char *)buffer, capacity);
        if (link_size < 0) return git_result_from_errno(errno);
        if ((uint64_t)link_size >= capacity) return GitResult::TooLarge;
        *size = (uint64_t)link_size;
        *is_symbolic_link = true;
        return GitResult::Ok;
    }
    uint64_t read_size = 0;
    uint64_t line_size = INVALID_OFFSET;
    result = GitResult::Ok;
    // A read that already holds the line terminator is complete whatever follows it, which spares the
    // read that would only report the end of the file.
    while (line_size == INVALID_OFFSET && read_size < capacity) {
        git_system_call_count_add();
        ssize_t count = read(descriptor, buffer + read_size, capacity - read_size);
        if (count < 0) {
            if (errno == EINTR) continue;
            // A directory opens but cannot be read: there is no file at the path.
            result = errno == EISDIR ? GitResult::NotFound : GitResult::SystemError;
            break;
        }
        if (count == 0) {
            line_size = read_size;
            break;
        }
        uint64_t newline_offset = string_find_byte(String{buffer + read_size, (uint64_t)count}, '\n', 0);
        if (newline_offset != INVALID_OFFSET) line_size = read_size + newline_offset;
        read_size += (uint64_t)count;
    }
    git_file_close(descriptor);
    if (result != GitResult::Ok) return result;
    if (line_size == INVALID_OFFSET) return GitResult::TooLarge;
    *size = line_size;
    return GitResult::Ok;
}

GitResult git_path_resolve(String path, GitPathBuffer *resolved_path) {
    GitPathBuffer unresolved;
    git_path_buffer_set(&unresolved, path);
    git_path_buffer_set(resolved_path, String{});
    if (unresolved.is_invalid || unresolved.size >= PATH_MAX) {
        resolved_path->is_invalid = true;
        return GitResult::NotFound;
    }
    char resolved[PATH_MAX];
    git_system_call_count_add();
    if (realpath((const char *)unresolved.bytes, resolved) == nullptr) {
        resolved_path->is_invalid = true;
        return git_result_from_errno(errno);
    }
    git_path_buffer_set(resolved_path, string_from_c_string(resolved));
    return GitResult::Ok;
}

GitResult git_directory_open(GitDirectory *directory, const GitPathBuffer *path) {
    directory->handle = nullptr;
    if (path->is_invalid) return GitResult::NotFound;
    git_system_call_count_add();
    DIR *handle = opendir((const char *)path->bytes);
    if (handle == nullptr) return git_result_from_errno(errno);
    directory->handle = handle;
    return GitResult::Ok;
}

GitResult git_directory_read_next(GitDirectory *directory, GitDirectoryEntry *entry, bool *has_entry) {
    *has_entry = false;
    for (;;) {
        // readdir() returns null at the end and after an error alike; only errno tells them apart.
        errno = 0;
        struct dirent *system_entry = readdir((DIR *)directory->handle);
        if (system_entry == nullptr) return errno == 0 ? GitResult::Ok : GitResult::SystemError;
        String name = {(const uint8_t *)system_entry->d_name, system_entry->d_namlen};
        if (string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) continue;
        entry->name = name;
        entry->kind = GitDirectoryEntryKind::Other;
        if (system_entry->d_type == DT_REG) entry->kind = GitDirectoryEntryKind::File;
        if (system_entry->d_type == DT_DIR) entry->kind = GitDirectoryEntryKind::Directory;
        *has_entry = true;
        return GitResult::Ok;
    }
}

void git_directory_close(GitDirectory *directory) {
    if (directory->handle == nullptr) return;
    git_system_call_count_add();
    closedir((DIR *)directory->handle);
    directory->handle = nullptr;
}

String git_environment_read(const char *name) {
    const char *value = getenv(name);
    return value == nullptr ? String{} : string_from_c_string(value);
}
