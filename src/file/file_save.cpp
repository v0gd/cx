#include "file/file.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/acl.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <xattr_flags.h>

#include "base/string.h"
#include "file/file_internal.h"
#include "text/utf8.h"

// As many as the OS itself follows before it gives up with ELOOP.
constexpr uint32_t SYMBOLIC_LINK_LIMIT = 32;
constexpr uint32_t TEMPORARY_NAME_ATTEMPT_LIMIT = 16;
constexpr uint64_t TEMPORARY_NAME_FILE_NAME_SIZE_LIMIT = 200;
constexpr uint32_t PERMISSION_BITS = 07777;

static bool error_is_denial(int32_t error) {
    return file_result_from_errno(error) == FileResult::AccessDenied;
}

static int32_t file_operation_check_access(FileOperations *operations, int32_t directory_descriptor, const char *name,
                                           int32_t access) {
    if (file_operation_is_failing(operations)) return -1;
    return faccessat(directory_descriptor, name, access, AT_EACCESS | AT_SYMLINK_NOFOLLOW);
}

static int64_t file_operation_read_link(FileOperations *operations, int32_t directory_descriptor, const char *name,
                                        char *target, uint64_t target_capacity) {
    if (file_operation_is_failing(operations)) return -1;
    return readlinkat(directory_descriptor, name, target, target_capacity);
}

static int32_t file_operation_truncate(FileOperations *operations, int32_t descriptor, uint64_t size) {
    if (file_operation_is_failing(operations)) return -1;
    int32_t result;
    do {
        result = ftruncate(descriptor, (off_t)size);
    } while (result != 0 && errno == EINTR);
    return result;
}

static int32_t file_operation_set_owner(FileOperations *operations, int32_t descriptor, uid_t user, gid_t group) {
    if (file_operation_is_failing(operations)) return -1;
    int32_t result;
    do {
        result = fchown(descriptor, user, group);
    } while (result != 0 && errno == EINTR);
    return result;
}

static int32_t file_operation_set_mode(FileOperations *operations, int32_t descriptor, uint32_t mode) {
    if (file_operation_is_failing(operations)) return -1;
    int32_t result;
    do {
        result = fchmod(descriptor, (mode_t)mode);
    } while (result != 0 && errno == EINTR);
    return result;
}

static int32_t file_operation_set_flags(FileOperations *operations, int32_t descriptor, uint32_t flags) {
    if (file_operation_is_failing(operations)) return -1;
    return fchflags(descriptor, flags);
}

static int32_t file_operation_set_creation_time(FileOperations *operations, int32_t descriptor,
                                                struct timespec creation_time) {
    if (file_operation_is_failing(operations)) return -1;
    struct attrlist attributes = {};
    attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
    attributes.commonattr = ATTR_CMN_CRTIME;
    return fsetattrlist(descriptor, &attributes, &creation_time, sizeof(creation_time), 0);
}

// Null with errno ENOENT when the file has no access control list.
static acl_t file_operation_read_access_control_list(FileOperations *operations, int32_t descriptor) {
    if (file_operation_is_failing(operations)) return nullptr;
    return acl_get_fd(descriptor);
}

static int32_t file_operation_set_access_control_list(FileOperations *operations, int32_t descriptor,
                                                      acl_t access_control_list) {
    if (file_operation_is_failing(operations)) return -1;
    return acl_set_fd(descriptor, access_control_list);
}

static int64_t file_operation_list_attributes(FileOperations *operations, int32_t descriptor, char *names,
                                              uint64_t names_capacity) {
    if (file_operation_is_failing(operations)) return -1;
    return flistxattr(descriptor, names, names_capacity, 0);
}

static int64_t file_operation_read_attribute(FileOperations *operations, int32_t descriptor, const char *name,
                                             uint8_t *value, uint64_t value_capacity) {
    if (file_operation_is_failing(operations)) return -1;
    return fgetxattr(descriptor, name, value, value_capacity, 0, 0);
}

static int32_t file_operation_set_attribute(FileOperations *operations, int32_t descriptor, const char *name,
                                            const uint8_t *value, uint64_t value_size) {
    if (file_operation_is_failing(operations)) return -1;
    return fsetxattr(descriptor, name, value, value_size, 0, 0);
}

// The bytes that are free for this user on the volume of `descriptor`.
static int32_t file_operation_read_free_size(FileOperations *operations, int32_t descriptor, uint64_t *free_size) {
    if (file_operation_is_failing(operations)) return -1;
    struct statfs volume;
    if (fstatfs(descriptor, &volume) != 0) return -1;
    if (__builtin_mul_overflow((uint64_t)volume.f_bavail, (uint64_t)volume.f_bsize, free_size)) *free_size = UINT64_MAX;
    return 0;
}

// The VOL_CAP_INT_ bits of the volume of `descriptor` that are both valid and set; 0 when they
// cannot be read, which is the answer of a volume that can do nothing special.
static uint32_t file_operation_read_volume_interfaces(FileOperations *operations, int32_t descriptor) {
    if (file_operation_is_failing(operations)) return 0;
    struct VolumeCapabilities {
        uint32_t size;
        vol_capabilities_attr_t capabilities;
    } __attribute__((aligned(4), packed));
    struct attrlist attributes = {};
    attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
    attributes.volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES;
    VolumeCapabilities volume = {};
    if (fgetattrlist(descriptor, &attributes, &volume, sizeof(volume), 0) != 0) return 0;
    return volume.capabilities.capabilities[VOL_CAPABILITIES_INTERFACES] &
           volume.capabilities.valid[VOL_CAPABILITIES_INTERFACES];
}

FileResult encoded_text_write(FileOperations *operations, const EncodedText *text, int32_t descriptor, uint8_t *buffer,
                              JobControl *control, bool is_cancellable) {
    EncodedTextCursor cursor = {};
    uint64_t offset = 0;
    for (;;) {
        if (is_cancellable && job_control_is_cancel_requested(control)) return FileResult::Cancelled;
        String bytes = encoded_text_next(text, &cursor, buffer);
        if (bytes.size == 0) break;
        if (file_operation_write(operations, descriptor, bytes.data, bytes.size, offset) != 0) {
            return file_result_from_errno(errno);
        }
        offset += bytes.size;
        job_control_add_done_size(control, bytes.size);
    }
    ASSERT(offset == text->size);
    return FileResult::Ok;
}

FileResult encoded_text_verify(FileOperations *operations, const EncodedText *text, int32_t descriptor, uint8_t *buffer,
                               uint8_t *read_buffer, JobControl *control, bool is_cancellable) {
    EncodedTextCursor cursor = {};
    uint64_t offset = 0;
    for (;;) {
        if (is_cancellable && job_control_is_cancel_requested(control)) return FileResult::Cancelled;
        String bytes = encoded_text_next(text, &cursor, buffer);
        if (bytes.size == 0) break;
        int64_t read_size = file_operation_read(operations, descriptor, read_buffer, bytes.size, offset);
        if (read_size < 0) return file_result_from_errno(errno);
        if ((uint64_t)read_size != bytes.size || memcmp(read_buffer, bytes.data, bytes.size) != 0) {
            return FileResult::VerifyFailed;
        }
        offset += bytes.size;
        job_control_add_done_size(control, bytes.size);
    }
    int64_t read_size = file_operation_read(operations, descriptor, read_buffer, 1, offset);
    if (read_size < 0) return file_result_from_errno(errno);
    return read_size == 0 ? FileResult::Ok : FileResult::VerifyFailed;
}

// Where a path leads once its symbolic links are followed: a name in an open directory, and the
// file that has this name now, if there is one.
struct FileTarget {
    int32_t directory_descriptor;
    char name[NAME_MAX + 1];
    bool has_old_file;
    struct stat old_status;
    int32_t old_descriptor;   // -1 also when the old file exists but cannot be opened for reading
    // Open for writing only, when the old file cannot be opened for reading but for writing.
    int32_t old_write_descriptor;
};

static void file_target_close(FileTarget *target) {
    file_descriptor_close(target->old_descriptor);
    file_descriptor_close(target->old_write_descriptor);
    file_descriptor_close(target->directory_descriptor);
    target->old_descriptor = -1;
    target->old_write_descriptor = -1;
    target->directory_descriptor = -1;
}

// Follows `path`. The descriptors of `target` are -1 or open afterwards, whatever the result, and
// the caller closes them. With `should_make_directories` the directories that `path` itself names
// and that are missing are made.
static FileResult file_target_open(FileOperations *operations, String path, bool should_make_directories,
                                   FileTarget *target) {
    *target = {};
    target->directory_descriptor = -1;
    target->old_descriptor = -1;
    target->old_write_descriptor = -1;
    // The path being followed: `path` first, then the target of each symbolic link in turn.
    char followed_path[PATH_MAX];
    if (!file_path_to_c_string(path, followed_path)) return FileResult::SystemError;

    for (uint32_t link_count = 0; link_count <= SYMBOLIC_LINK_LIMIT; link_count += 1) {
        String followed = string_from_c_string(followed_path);
        if (followed.size == 0) return FileResult::NotFound;
        if (followed.data[followed.size - 1] == '/') return FileResult::IsDirectory;
        uint64_t separator_offset = string_find_last_byte(followed, '/');
        uint64_t name_offset = separator_offset == INVALID_OFFSET ? 0 : separator_offset + 1;
        String name = string_slice(followed, name_offset, followed.size);
        if (string_equals(name, string_literal(".")) || string_equals(name, string_literal(".."))) {
            return FileResult::IsDirectory;
        }
        if (name.size > NAME_MAX) return FileResult::SystemError;
        memcpy(target->name, name.data, name.size + 1);

        // A relative path starts at the working directory, a relative link at the directory it is in.
        // Nothing below reads a directory, and one that may be searched but not read can be saved to.
        int32_t start_descriptor = target->directory_descriptor >= 0 ? target->directory_descriptor : AT_FDCWD;
        int32_t directory_descriptor;
        if (name_offset == 0) {
            directory_descriptor = file_operation_open(operations, start_descriptor, ".", O_SEARCH, 0);
        } else {
            followed_path[maximum<uint64_t>(name_offset - 1, 1)] = 0;
            if (should_make_directories && link_count == 0) {
                directory_descriptor = file_operation_open_directory(operations, start_descriptor, followed_path, 0777);
            } else {
                directory_descriptor = file_operation_open(operations, start_descriptor, followed_path, O_SEARCH, 0);
            }
        }
        if (directory_descriptor < 0) return file_result_from_errno(errno);
        file_descriptor_close(target->directory_descriptor);
        target->directory_descriptor = directory_descriptor;

        // Without O_NONBLOCK, opening a pipe that nobody writes to would never return.
        int32_t old_descriptor =
            file_operation_open(operations, directory_descriptor, target->name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0);
        if (old_descriptor >= 0) {
            target->old_descriptor = old_descriptor;
            if (file_operation_read_status(operations, old_descriptor, &target->old_status) != 0) {
                return file_result_from_errno(errno);
            }
            if (S_ISREG(target->old_status.st_mode)) file_descriptor_set_blocking(old_descriptor);
            target->has_old_file = true;
            return FileResult::Ok;
        }
        if (errno == ENOENT) return FileResult::Ok;
        if (errno == ELOOP) {
            int64_t link_size =
                file_operation_read_link(operations, directory_descriptor, target->name, followed_path, PATH_MAX - 1);
            if (link_size < 0) return file_result_from_errno(errno);
            if (link_size >= PATH_MAX - 1) return FileResult::SystemError;
            followed_path[link_size] = 0;
            continue;
        }

        // Something is there that cannot be opened for reading. What it is still decides the result.
        int32_t open_error = errno;
        if (file_operation_read_status_at(operations, directory_descriptor, target->name, &target->old_status) != 0) {
            return file_result_from_errno(open_error);
        }
        if (S_ISLNK(target->old_status.st_mode)) return FileResult::SystemError;
        // A file that the process may not read can still be replaced. One that cannot be opened for
        // any other reason is not touched: what step 4 could not read would be lost without a word.
        if (S_ISREG(target->old_status.st_mode) && !error_is_denial(open_error)) return file_result_from_errno(open_error);
        target->has_old_file = true;
        if (!S_ISREG(target->old_status.st_mode)) return FileResult::Ok;
        // Step 4 needs a descriptor: permission bits are never changed through a name, which may
        // lead to another file by then.
        target->old_write_descriptor =
            file_operation_open(operations, directory_descriptor, target->name, O_WRONLY | O_NOFOLLOW | O_NONBLOCK, 0);
        if (target->old_write_descriptor >= 0 &&
            file_operation_read_status(operations, target->old_write_descriptor, &target->old_status) != 0) {
            return file_result_from_errno(errno);
        }
        if (S_ISREG(target->old_status.st_mode)) file_descriptor_set_blocking(target->old_write_descriptor);
        return FileResult::Ok;
    }
    return FileResult::SystemError;
}

static void temporary_name_format(const char *name, char *temporary_name) {
    String file_name = string_from_c_string(name);
    if (file_name.size > TEMPORARY_NAME_FILE_NAME_SIZE_LIMIT) {
        // Cut where a code point ends: file systems refuse names that are not valid UTF-8. Some
        // also refuse a name that ends with a dot or a space.
        file_name.size = utf8_step_start(file_name, TEMPORARY_NAME_FILE_NAME_SIZE_LIMIT);
        while (file_name.size > 0 &&
               (file_name.data[file_name.size - 1] == '.' || file_name.data[file_name.size - 1] == ' ')) {
            file_name.size -= 1;
        }
    }
    StringBuilder builder = {(uint8_t *)temporary_name, 0, NAME_MAX, false};
    string_builder_append(&builder, string_literal(".cx-save-"));
    string_builder_append_hexadecimal(&builder, arc4random(), 8);
    string_builder_append_byte(&builder, '-');
    string_builder_append(&builder, file_name);
    temporary_name[builder.size] = 0;
}

static FileResult temporary_file_create(FileOperations *operations, const FileTarget *target, FileSaveRecord *record,
                                        char *temporary_name, int32_t *temporary_descriptor) {
    // The umask applies to a new file. A file that replaces another gets the permission bits of
    // that one, and until then nobody else has any business with it.
    uint32_t mode = target->has_old_file ? 0600 : 0666;
    for (uint32_t attempt_index = 0; attempt_index < TEMPORARY_NAME_ATTEMPT_LIMIT; attempt_index += 1) {
        temporary_name_format(target->name, temporary_name);
        if (record != nullptr && record->descriptor >= 0) {
            // The record names only a name that nothing has: what has it afterwards, this save made.
            struct stat status;
            if (fstatat(target->directory_descriptor, temporary_name, &status, AT_SYMLINK_NOFOLLOW) == 0) continue;
            file_save_record_write(record, FileSaveRecordState::Intent, temporary_name, nullptr, 0);
        }
        int32_t descriptor = file_operation_open(operations, target->directory_descriptor, temporary_name,
                                                 O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, mode);
        if (descriptor >= 0) {
            struct stat status;
            if (record != nullptr && record->descriptor >= 0 && fstat(descriptor, &status) == 0) {
                file_save_record_write(record, FileSaveRecordState::Created, temporary_name, &status, 0);
            }
            *temporary_descriptor = descriptor;
            return FileResult::Ok;
        }
        if (errno != EEXIST) return file_result_from_errno(errno);
    }
    return FileResult::SystemError;
}

// Step 4 may have handed the temporary file an access control list that forbids removing it. The
// list goes first then.
static void temporary_file_remove(FileOperations *operations, int32_t directory_descriptor, const char *temporary_name,
                                  int32_t temporary_descriptor) {
    if (file_operation_unlink(operations, directory_descriptor, temporary_name) == 0 || !error_is_denial(errno)) return;
    acl_t empty_list = acl_init(0);
    if (empty_list == nullptr) return;
    file_operation_set_access_control_list(operations, temporary_descriptor, empty_list);
    acl_free(empty_list);
    file_operation_unlink(operations, directory_descriptor, temporary_name);
}

// False when the system denied reading the names or a value: the temporary file has not all of them.
static bool attributes_keep(FileOperations *operations, int32_t old_descriptor, int32_t temporary_descriptor) {
    int64_t names_size = file_operation_list_attributes(operations, old_descriptor, nullptr, 0);
    if (names_size < 0 && error_is_denial(errno)) return false;
    if (names_size <= 0 || (uint64_t)names_size > FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT) return true;

    // Room for the names, the zero byte that ends them whatever the file system returned, and one value.
    Arena arena = arena_create(2 * FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT + 1);
    char *names = (char *)arena_allocate(&arena, (uint64_t)names_size + 1, 1);
    names_size = file_operation_list_attributes(operations, old_descriptor, names, (uint64_t)names_size);
    bool is_denied = names_size < 0 && error_is_denial(errno);
    uint64_t arena_used_size = arena.used_size;
    for (int64_t name_offset = 0; name_offset < names_size;) {
        const char *name = names + name_offset;
        name_offset += (int64_t)strlen(name) + 1;
        if (xattr_preserve_for_intent(name, XATTR_OPERATION_INTENT_SAVE) == 0 &&
            xattr_preserve_for_intent(name, XATTR_OPERATION_INTENT_COPY) == 0) {
            continue;
        }
        int64_t value_size = file_operation_read_attribute(operations, old_descriptor, name, nullptr, 0);
        if (value_size < 0 && error_is_denial(errno)) is_denied = true;
        if (value_size < 0 || (uint64_t)value_size > FILE_EXTENDED_ATTRIBUTE_SIZE_LIMIT) continue;
        uint8_t *value = arena_allocate(&arena, (uint64_t)value_size, 1);
        ASSERT(value != nullptr);
        value_size = file_operation_read_attribute(operations, old_descriptor, name, value, (uint64_t)value_size);
        if (value_size >= 0) {
            file_operation_set_attribute(operations, temporary_descriptor, name, value, (uint64_t)value_size);
        } else if (error_is_denial(errno)) {
            is_denied = true;
        }
        arena_rewind(&arena, arena_used_size);
    }
    arena_destroy(&arena);
    return !is_denied;
}

static void access_control_list_keep(FileOperations *operations, int32_t old_descriptor, int32_t temporary_descriptor) {
    acl_t old_list = file_operation_read_access_control_list(operations, old_descriptor);
    if (old_list != nullptr) {
        file_operation_set_access_control_list(operations, temporary_descriptor, old_list);
        acl_free(old_list);
        return;
    }
    if (errno != ENOENT) return;
    // The old file has no list, but the temporary file may have inherited entries from the
    // directory, which would let in whoever the old file kept out.
    acl_t inherited_list = file_operation_read_access_control_list(operations, temporary_descriptor);
    if (inherited_list == nullptr) return;
    acl_free(inherited_list);
    acl_t empty_list = acl_init(0);
    if (empty_list == nullptr) return;
    file_operation_set_access_control_list(operations, temporary_descriptor, empty_list);
    acl_free(empty_list);
}

// Step 4. Nothing here can fail the save. False when the system denied reading extended attributes
// of the old file through its descriptor.
static bool metadata_keep(FileOperations *operations, const FileTarget *target, int32_t temporary_descriptor) {
    const struct stat *old_status = &target->old_status;
    int32_t old_descriptor = target->old_descriptor;
    uint32_t old_mode = old_status->st_mode & PERMISSION_BITS;
    if (old_descriptor < 0) old_descriptor = target->old_write_descriptor;
    // The read bit is what lets extended attributes be read, also through a descriptor that an
    // access control list let the process open for reading. Only the owner gets through here, and
    // the old bits come back as soon as the extended attributes are read.
    bool has_changed_old_mode = old_descriptor >= 0 && (old_mode & S_IRUSR) == 0 &&
                                file_operation_set_mode(operations, old_descriptor, old_mode | S_IRUSR) == 0;
    // The permission bits and the access control list of the old file may forbid writing extended
    // attributes, so those come first.
    bool has_read_attributes = old_descriptor < 0 || attributes_keep(operations, old_descriptor, temporary_descriptor);
    if (has_changed_old_mode) file_operation_set_mode(operations, old_descriptor, old_mode);
    struct stat status;
    bool has_status = file_operation_read_status(operations, temporary_descriptor, &status) == 0;
    bool has_old_owner = has_status && status.st_uid == old_status->st_uid && status.st_gid == old_status->st_gid;
    if (has_status && !has_old_owner) {
        has_old_owner =
            file_operation_set_owner(operations, temporary_descriptor, old_status->st_uid, old_status->st_gid) == 0;
        // Whoever may not give the file away may still be allowed to keep its group.
        if (!has_old_owner && status.st_gid != old_status->st_gid) {
            file_operation_set_owner(operations, temporary_descriptor, (uid_t)-1, old_status->st_gid);
        }
    }
    // The bits that lend the identity of the owner or the group to whoever runs the file are for
    // the old owner and group only.
    uint32_t mode = old_mode;
    if (!has_old_owner) mode &= ~(uint32_t)(S_ISUID | S_ISGID);
    file_operation_set_mode(operations, temporary_descriptor, mode);

    uint32_t flags = old_status->st_flags & (UF_HIDDEN | UF_NODUMP);
    if (flags != 0) file_operation_set_flags(operations, temporary_descriptor, flags);
    file_operation_set_creation_time(operations, temporary_descriptor, old_status->st_birthtimespec);
    if (old_descriptor >= 0) access_control_list_keep(operations, old_descriptor, temporary_descriptor);
    return has_read_attributes;
}

// Everything one file_save call works with.
struct Save {
    const FileSaveRequest *request;
    FileSaveOutcome *outcome;
    JobControl *control;
    FileOperations *operations;
    EncodedText text;
    FileTarget target;
    uint8_t *buffer;        // FILE_TRANSFER_SIZE bytes for encoded_text_next
    uint8_t *read_buffer;   // FILE_TRANSFER_SIZE bytes for reading back
};

// The two functions of step 5 either put the temporary file in place and return Ok, or return
// another result while the temporary name still leads to the temporary file.

static FileResult save_put_in_place(Save *save, const char *temporary_name, uint32_t volume_interfaces) {
    FileOperations *operations = save->operations;
    const FileTarget *target = &save->target;
    if ((volume_interfaces & VOL_CAP_INT_RENAME_EXCL) != 0) {
        if (file_operation_rename(operations, target->directory_descriptor, temporary_name, target->name, RENAME_EXCL) ==
            0) {
            return FileResult::Ok;
        }
        if (errno == EEXIST) return FileResult::ChangedOnDisk;
        if (errno != ENOTSUP) return file_result_from_errno(errno);
    }
    struct stat status;
    if (file_operation_read_status_at(operations, target->directory_descriptor, target->name, &status) == 0) {
        return FileResult::ChangedOnDisk;
    }
    if (errno != ENOENT) return file_result_from_errno(errno);
    if (file_operation_rename(operations, target->directory_descriptor, temporary_name, target->name, 0) != 0) {
        return file_result_from_errno(errno);
    }
    return FileResult::Ok;
}

static FileResult save_swap_in(Save *save, const char *temporary_name, const struct stat *temporary_status,
                               uint32_t volume_interfaces) {
    FileOperations *operations = save->operations;
    const FileSaveRequest *request = save->request;
    const FileTarget *target = &save->target;
    if (!request->should_overwrite_changed_file) {
        struct stat status;
        if (file_operation_read_status_at(operations, target->directory_descriptor, target->name, &status) != 0) {
            return errno == ENOENT ? FileResult::ChangedOnDisk : file_result_from_errno(errno);
        }
        FileIdentity identity = file_identity_from_status(&status);
        if (!file_identity_equals(&identity, &request->expected_identity)) return FileResult::ChangedOnDisk;
    }
    if ((volume_interfaces & VOL_CAP_INT_RENAME_SWAP) != 0) {
        if (file_operation_rename(operations, target->directory_descriptor, temporary_name, target->name, RENAME_SWAP) ==
            0) {
            FileResult result = FileResult::Ok;
            if (!request->should_overwrite_changed_file) {
                struct stat swapped_status;
                if (file_operation_read_status_at(operations, target->directory_descriptor, temporary_name,
                                                  &swapped_status) != 0) {
                    result = file_result_from_errno(errno);
                } else {
                    FileIdentity swapped_identity = file_identity_from_status(&swapped_status);
                    if (!file_identity_equals(&swapped_identity, &request->expected_identity))
                        result = FileResult::ChangedOnDisk;
                }
            }
            if (result == FileResult::Ok &&
                file_operation_unlink(operations, target->directory_descriptor, temporary_name) != 0) {
                result = file_result_from_errno(errno);
            }
            if (result == FileResult::Ok) return FileResult::Ok;
            // Not the file that was expected, or one that cannot be looked at or removed: it goes
            // back where it was. When even that fails, the path holds the new file and the other
            // one stays under the temporary name: it is not ours to remove.
            if (file_operation_rename(operations, target->directory_descriptor, temporary_name, target->name, RENAME_SWAP) !=
                0) {
                return FileResult::Ok;
            }
            // Whoever replaced or wrote the path while it held the new file meant the path: what
            // came back under the temporary name is theirs then, and returns to the path.
            struct stat returned_status;
            if (file_operation_read_status_at(operations, target->directory_descriptor, temporary_name, &returned_status) ==
                0) {
                FileIdentity returned_identity = file_identity_from_status(&returned_status);
                FileIdentity temporary_identity = file_identity_from_status(temporary_status);
                if (!file_identity_equals(&returned_identity, &temporary_identity)) {
                    file_operation_rename(operations, target->directory_descriptor, temporary_name, target->name, 0);
                }
            }
            return result;
        }
        if (errno == ENOENT) {
            if (!request->should_overwrite_changed_file) return FileResult::ChangedOnDisk;
            return save_put_in_place(save, temporary_name, volume_interfaces);
        }
        if (errno != ENOTSUP) return file_result_from_errno(errno);
    }
    if (file_operation_rename(operations, target->directory_descriptor, temporary_name, target->name, 0) != 0) {
        return file_result_from_errno(errno);
    }
    return FileResult::Ok;
}

static uint64_t progress_total_size(uint64_t text_size, uint64_t pass_count) {
    uint64_t total_size;
    if (__builtin_mul_overflow(text_size, pass_count, &total_size)) return UINT64_MAX;
    return total_size;
}

// Steps 2 to 5. `is_refused` is set when the directory did not let the temporary file be made or
// take the place of the old file, which an in-place rewrite does not need.
static FileResult save_replace(Save *save, bool *is_refused) {
    FileOperations *operations = save->operations;
    const FileTarget *target = &save->target;
    *is_refused = false;
    job_control_set_total_size(save->control, progress_total_size(save->text.size, 2));

    char temporary_name[NAME_MAX + 1];
    int32_t temporary_descriptor = -1;
    FileSaveRecord record;
    file_save_record_begin(&record, save->request->recovery_owner_id, target->directory_descriptor, save->request->path,
                           &save->request->expected_identity);
    FileResult result = temporary_file_create(operations, target, &record, temporary_name, &temporary_descriptor);
    if (result != FileResult::Ok) {
        file_save_record_end(&record);
        *is_refused = result == FileResult::AccessDenied && target->has_old_file;
        return result;
    }

    if (save->text.size > 0 && file_operation_reserve(operations, temporary_descriptor, save->text.size) != 0 &&
        errno == ENOSPC) {
        result = FileResult::NoSpace;
    }
    if (result == FileResult::Ok) {
        result = encoded_text_write(operations, &save->text, temporary_descriptor, save->buffer, save->control, true);
    }
    if (result == FileResult::Ok && file_operation_sync(operations, temporary_descriptor) != 0) {
        result = file_result_from_errno(errno);
    }
    if (result == FileResult::Ok) {
        result = encoded_text_verify(operations, &save->text, temporary_descriptor, save->buffer, save->read_buffer,
                                     save->control, true);
    }
    bool has_read_attributes = true;
    if (result == FileResult::Ok && target->has_old_file) {
        has_read_attributes = metadata_keep(operations, target, temporary_descriptor);
    }

    struct stat status;
    if (result == FileResult::Ok && file_operation_read_status(operations, temporary_descriptor, &status) != 0) {
        result = file_result_from_errno(errno);
    }
    if (result == FileResult::Ok && (uint64_t)status.st_size != save->text.size) result = FileResult::VerifyFailed;
    if (result == FileResult::Ok) {
        file_save_record_write(&record, FileSaveRecordState::Complete, temporary_name, &status, save->text.size);
    }
    uint32_t volume_interfaces = 0;
    if (result == FileResult::Ok) {
        volume_interfaces = file_operation_read_volume_interfaces(operations, target->directory_descriptor);
    }
    if (result == FileResult::Ok && job_control_is_cancel_requested(save->control)) result = FileResult::Cancelled;
    if (result == FileResult::Ok) {
        result = target->has_old_file ? save_swap_in(save, temporary_name, &status, volume_interfaces)
                                      : save_put_in_place(save, temporary_name, volume_interfaces);
        *is_refused = result == FileResult::AccessDenied && target->has_old_file;
    }
    if (result != FileResult::Ok) {
        temporary_file_remove(operations, target->directory_descriptor, temporary_name, temporary_descriptor);
        file_descriptor_close(temporary_descriptor);
        file_save_record_end(&record);
        return result;
    }
    file_save_record_end(&record);

    // FAT and exFAT number an empty file by the place of its directory entry: under its own name it
    // has another inode number than it had under the temporary one.
    struct stat status_in_place;
    if (file_operation_read_status(operations, temporary_descriptor, &status_in_place) == 0) status = status_in_place;
    save->outcome->identity = file_identity_from_status(&status);
    save->outcome->has_changed_owner =
        target->has_old_file && (status.st_uid != target->old_status.st_uid || status.st_gid != target->old_status.st_gid);
    save->outcome->has_unread_extended_attributes = !has_read_attributes;
    file_operation_sync_directory(operations, target->directory_descriptor);
    file_descriptor_close(temporary_descriptor);
    return FileResult::Ok;
}

// ChangedOnDisk unless the path still leads to the file that was looked at in step 1 and, where
// the request asks for it, that file is still the expected one.
static FileResult save_check_old_file_again(Save *save) {
    const FileTarget *target = &save->target;
    struct stat status;
    if (file_operation_read_status_at(save->operations, target->directory_descriptor, target->name, &status) != 0) {
        return errno == ENOENT ? FileResult::ChangedOnDisk : file_result_from_errno(errno);
    }
    if (status.st_dev != target->old_status.st_dev || status.st_ino != target->old_status.st_ino)
        return FileResult::ChangedOnDisk;
    FileIdentity identity = file_identity_from_status(&status);
    if (!save->request->should_overwrite_changed_file &&
        !file_identity_equals(&identity, &save->request->expected_identity)) {
        return FileResult::ChangedOnDisk;
    }
    return FileResult::Ok;
}

static FileResult save_rewrite_in_place(Save *save) {
    FileOperations *operations = save->operations;
    const FileSaveRequest *request = save->request;
    const FileTarget *target = &save->target;
    // A replacement that the directory refused may have counted bytes before it came here.
    if (save->control != nullptr) save->control->done_size.store(0, std::memory_order_relaxed);
    job_control_set_total_size(save->control, progress_total_size(save->text.size, 4));

    uint32_t old_mode = target->old_status.st_mode & PERMISSION_BITS;
    bool has_changed_mode = false;
    int32_t open_flags = O_RDWR | O_NOFOLLOW | O_NONBLOCK;
    int32_t descriptor = file_operation_open(operations, target->directory_descriptor, target->name, open_flags, 0);
    if (descriptor < 0 && error_is_denial(errno) && request->should_replace_read_only_file && target->old_descriptor >= 0) {
        // Only the owner gets here, and the old bits come back when the rewrite ends.
        if (file_operation_set_mode(operations, target->old_descriptor, old_mode | S_IRUSR | S_IWUSR) != 0) {
            return file_result_from_errno(errno);
        }
        has_changed_mode = true;
        descriptor = file_operation_open(operations, target->directory_descriptor, target->name, open_flags, 0);
    }
    FileResult result = descriptor < 0 ? file_result_from_errno(errno) : FileResult::Ok;

    struct stat status;
    if (result == FileResult::Ok && file_operation_read_status(operations, descriptor, &status) != 0) {
        result = file_result_from_errno(errno);
    }
    if (result == FileResult::Ok &&
        (status.st_dev != target->old_status.st_dev || status.st_ino != target->old_status.st_ino)) {
        result = FileResult::ChangedOnDisk;
    }
    if (result == FileResult::Ok) file_descriptor_set_blocking(descriptor);
    uint64_t free_size = 0;
    if (result == FileResult::Ok && file_operation_read_free_size(operations, descriptor, &free_size) != 0) {
        result = file_result_from_errno(errno);
    }
    if (result == FileResult::Ok && free_size < save->text.size) result = FileResult::NoSpace;

    FileRecoveryFiles recovery_files = {};
    recovery_files.directory_descriptor = -1;
    recovery_files.content_descriptor = -1;
    if (result == FileResult::Ok) {
        result = file_recovery_files_create(operations, &recovery_files, &save->text, request->path, save->buffer,
                                            save->read_buffer, save->control);
    }
    // The recovery file may lie on the volume of the file and have taken the room that was found there.
    if (result == FileResult::Ok) {
        if (file_operation_read_free_size(operations, descriptor, &free_size) != 0) {
            result = file_result_from_errno(errno);
        } else if (free_size < save->text.size) {
            result = FileResult::NoSpace;
        }
        if (result != FileResult::Ok) file_recovery_files_remove(operations, &recovery_files);
    }
    if (result == FileResult::Ok && job_control_is_cancel_requested(save->control)) {
        result = FileResult::Cancelled;
        file_recovery_files_remove(operations, &recovery_files);
    }
    if (result == FileResult::Ok) {
        result = save_check_old_file_again(save);
        if (result != FileResult::Ok) file_recovery_files_remove(operations, &recovery_files);
    }
    if (result != FileResult::Ok) {
        if (has_changed_mode) file_operation_set_mode(operations, target->old_descriptor, old_mode);
        file_recovery_files_close(&recovery_files);
        file_descriptor_close(descriptor);
        return result;
    }

    // From here on the old file is being destroyed. Whatever goes wrong, the recovery files stay.
    result = encoded_text_write(operations, &save->text, descriptor, save->buffer, save->control, false);
    if (result == FileResult::Ok && file_operation_truncate(operations, descriptor, save->text.size) != 0) {
        result = FileResult::SystemError;
    }
    if (result == FileResult::Ok && file_operation_sync(operations, descriptor) != 0) result = FileResult::SystemError;
    if (result == FileResult::Ok) {
        result =
            encoded_text_verify(operations, &save->text, descriptor, save->buffer, save->read_buffer, save->control, false);
    }
    if (has_changed_mode) file_operation_set_mode(operations, descriptor, old_mode);
    if (file_operation_read_status(operations, descriptor, &status) == 0) {
        save->outcome->identity = file_identity_from_status(&status);
    } else {
        result = FileResult::SystemError;
    }
    if (result == FileResult::Ok && !file_recovery_files_remove(operations, &recovery_files))
        result = FileResult::SystemError;
    file_recovery_files_close(&recovery_files);
    file_descriptor_close(descriptor);
    return result == FileResult::Ok ? FileResult::Ok : FileResult::InPlaceRewriteIncomplete;
}

static FileResult save_run(Save *save) {
    FileOperations *operations = save->operations;
    const FileSaveRequest *request = save->request;
    FileTarget *target = &save->target;
    if (job_control_is_cancel_requested(save->control)) return FileResult::Cancelled;
    FileResult result =
        encoded_text_measure(&save->text, request->snapshot, request->encoding, request->has_byte_order_mark, save->control);
    if (result != FileResult::Ok) return result;
    result = file_target_open(operations, request->path, false, target);
    if (result != FileResult::Ok) return result;

    // Step 1.
    FileIdentity old_identity = {};
    if (target->has_old_file) {
        if (S_ISDIR(target->old_status.st_mode)) return FileResult::IsDirectory;
        if (!S_ISREG(target->old_status.st_mode)) return FileResult::NotRegularFile;
        old_identity = file_identity_from_status(&target->old_status);
    }
    if (!request->should_overwrite_changed_file && !file_identity_equals(&old_identity, &request->expected_identity)) {
        return FileResult::ChangedOnDisk;
    }
    bool needs_rewrite_in_place = false;
    if (target->has_old_file) {
        if (file_operation_check_access(operations, target->directory_descriptor, target->name, W_OK) != 0) {
            int32_t access_error = errno;
            // A name that has gone since it was opened is a changed file; step 5 deals with it
            // when changed files are to be overwritten.
            if (access_error == ENOENT && !request->should_overwrite_changed_file) return FileResult::ChangedOnDisk;
            if (access_error != ENOENT && !error_is_denial(access_error)) return file_result_from_errno(access_error);
            // Permission bits and access control lists answer EACCES and do not stand in the way
            // of replacing a file. A flag or a read-only volume would refuse that as well.
            if (access_error != ENOENT && (access_error != EACCES || !request->should_replace_read_only_file)) {
                return FileResult::AccessDenied;
            }
        }
        needs_rewrite_in_place = target->old_status.st_nlink > 1;
        if (!needs_rewrite_in_place &&
            file_operation_check_access(operations, target->directory_descriptor, ".", W_OK | X_OK) != 0) {
            if (!error_is_denial(errno)) return file_result_from_errno(errno);
            needs_rewrite_in_place = true;
        }
        // In a sticky directory only the owner of a file, or of the directory, may replace it.
        uid_t user = geteuid();
        if (!needs_rewrite_in_place && user != 0 && target->old_status.st_uid != user) {
            struct stat directory_status;
            if (file_operation_read_status(operations, target->directory_descriptor, &directory_status) != 0) {
                return file_result_from_errno(errno);
            }
            needs_rewrite_in_place = (directory_status.st_mode & S_ISVTX) != 0 && directory_status.st_uid != user;
        }
    }

    save->buffer = memory_reserve(2 * FILE_TRANSFER_SIZE);
    save->read_buffer = save->buffer + FILE_TRANSFER_SIZE;
    if (!needs_rewrite_in_place) {
        bool is_refused = false;
        result = save_replace(save, &is_refused);
        if (!is_refused) return result;
    }
    if (!request->should_rewrite_in_place) return FileResult::NeedsInPlaceRewrite;
    return save_rewrite_in_place(save);
}

FileResult file_save(const FileSaveRequest *request, FileSaveOutcome *outcome, JobControl *control) {
    FileOperations operations = {};
    Save save = {};
    save.request = request;
    save.outcome = outcome;
    save.control = control;
    save.operations = &operations;
    save.target.directory_descriptor = -1;
    save.target.old_descriptor = -1;
    save.target.old_write_descriptor = -1;
    *outcome = {};
    FileResult result = save_run(&save);
    file_target_close(&save.target);
    memory_release(save.buffer, 2 * FILE_TRANSFER_SIZE);
    file_fault_operation_count.store(operations.count, std::memory_order_relaxed);
    return result;
}

static FileResult write_all_run(FileOperations *operations, String path, String content, FileTarget *target) {
    FileResult result = file_target_open(operations, path, true, target);
    if (result != FileResult::Ok) return result;
    if (target->has_old_file && !S_ISREG(target->old_status.st_mode)) {
        return S_ISDIR(target->old_status.st_mode) ? FileResult::IsDirectory : FileResult::NotRegularFile;
    }

    Piece piece;
    DocumentSnapshot snapshot = document_snapshot_from_bytes(content, &piece);
    EncodedText text;
    result = encoded_text_measure(&text, &snapshot, FileEncoding::Utf8, false, nullptr);
    if (result != FileResult::Ok) return result;

    char temporary_name[NAME_MAX + 1];
    int32_t temporary_descriptor = -1;
    result = temporary_file_create(operations, target, nullptr, temporary_name, &temporary_descriptor);
    if (result != FileResult::Ok) return result;

    uint8_t *buffer = memory_reserve(FILE_TRANSFER_SIZE);
    if (text.size > 0 && file_operation_reserve(operations, temporary_descriptor, text.size) != 0 && errno == ENOSPC) {
        result = FileResult::NoSpace;
    }
    if (result == FileResult::Ok)
        result = encoded_text_write(operations, &text, temporary_descriptor, buffer, nullptr, false);
    memory_release(buffer, FILE_TRANSFER_SIZE);
    if (result == FileResult::Ok && file_operation_sync(operations, temporary_descriptor) != 0) {
        result = file_result_from_errno(errno);
    }
    if (result == FileResult::Ok && target->has_old_file) {
        file_operation_set_mode(operations, temporary_descriptor, target->old_status.st_mode & 0777);
    }
    if (result == FileResult::Ok &&
        file_operation_rename(operations, target->directory_descriptor, temporary_name, target->name, 0) != 0) {
        result = file_result_from_errno(errno);
    }
    if (result != FileResult::Ok) {
        file_operation_unlink(operations, target->directory_descriptor, temporary_name);
        file_descriptor_close(temporary_descriptor);
        return result;
    }
    file_operation_sync_directory(operations, target->directory_descriptor);
    file_descriptor_close(temporary_descriptor);
    return FileResult::Ok;
}

FileResult file_write_all(String path, String content) {
    FileOperations operations = {};
    FileTarget target;
    FileResult result = write_all_run(&operations, path, content, &target);
    file_target_close(&target);
    file_fault_operation_count.store(operations.count, std::memory_order_relaxed);
    return result;
}
