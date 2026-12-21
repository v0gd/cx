#include "file_test_helpers.h"

#include <sys/acl.h>
#include <sys/xattr.h>

// Tests of the points that the review of src/file left open.

constexpr uint64_t TEST_ARENA_SIZE = 64ull << 20;

static FileResult save_text(String path, String text, FileIdentity expected_identity, bool should_replace_read_only_file,
                            FileSaveOutcome *outcome) {
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(text, &piece);
    FileSaveRequest request = test_save_request(path, &snapshot, expected_identity);
    request.should_replace_read_only_file = should_replace_read_only_file;
    return file_save(&request, outcome, nullptr);
}

static bool attribute_equals(String path, const char *name, String value) {
    uint8_t buffer[256];
    ssize_t size = getxattr(test_c_string(path), name, buffer, sizeof(buffer), 0, 0);
    return size >= 0 && string_equals({buffer, (uint64_t)size}, value);
}

static bool has_access_control_list(String path) {
    acl_t list = acl_get_file(test_c_string(path), ACL_TYPE_EXTENDED);
    if (list == nullptr) return false;
    acl_free(list);
    return true;
}

static void shell_run(TestFiles *files, const char *command, String path) {
    StringBuilder builder = string_builder_create(PATH_MAX + 256, &files->arena);
    string_builder_append(&builder, string_from_c_string(command));
    string_builder_append(&builder, string_literal(" '"));
    string_builder_append(&builder, path);
    string_builder_append(&builder, string_literal("'"));
    CHECK(test_command_run(string_builder_string(&builder), &files->arena, 0, nullptr) == 0);
}

static uint32_t permission_bits(String path) {
    struct stat status;
    if (lstat(test_c_string(path), &status) != 0) return UINT32_MAX;
    return status.st_mode & 07777;
}

// A file with an extended attribute and an access control list that its owner may not read.
static void write_only_file_create(TestFiles *files, String path, String text, String attribute_value) {
    CHECK(test_file_write(path, text));
    CHECK(setxattr(test_c_string(path), "user.comment", attribute_value.data, attribute_value.size, 0, 0) == 0);
    shell_run(files, "/bin/chmod +a 'everyone deny writeextattr'", path);
    CHECK(chmod(test_c_string(path), 0200) == 0);
}

// A file that the owner may write to but not read hands on its extended attributes and its access
// control list like any other, and keeps its permission bits whether the save succeeds or fails.
static void test_save_keeps_metadata_of_unreadable_file() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    if (geteuid() == 0) {
        printf("test_save_keeps_metadata_of_unreadable_file: the superuser reads every file, not tested\n");
        test_files_end(&files);
        return;
    }
    String value = string_literal("a comment that must survive");
    String old_text = string_literal("old text\n");
    String new_text = string_literal("new text\n");
    FileSaveOutcome outcome = {};

    String path = test_path(&files, "write-only.txt");
    write_only_file_create(&files, path, old_text, value);
    FileIdentity old_identity = test_identity(path);
    CHECK(save_text(path, new_text, old_identity, false, &outcome) == FileResult::Ok);
    uint64_t operation_count = file_fault_operation_count.load();
    CHECK(permission_bits(path) == 0200 && test_identity(path).inode != old_identity.inode);
    CHECK(has_access_control_list(path));
    CHECK(chmod(test_c_string(path), 0600) == 0);
    CHECK(test_file_equals(path, new_text));
    CHECK(attribute_equals(path, "user.comment", value));
    CHECK(test_directory_entry_count(files.directory) == 1);

    // Every operation fails in turn. Only when the one that takes the owner's read permission away
    // again is the one that fails does the old file keep it.
    uint32_t changed_mode_count = 0;
    for (uint64_t operation_index = 0; operation_index < operation_count; operation_index += 1) {
        CHECK(unlink(test_c_string(path)) == 0);
        write_only_file_create(&files, path, old_text, value);
        old_identity = test_identity(path);
        file_fault = {FileFaultKind::Fail, operation_index};
        FileResult result = save_text(path, new_text, old_identity, false, &outcome);
        file_fault = {};
        uint32_t mode = permission_bits(path);
        CHECK(mode == 0200 || mode == 0600);
        changed_mode_count += mode == 0200 ? 0 : 1;
        CHECK(chmod(test_c_string(path), 0600) == 0);
        CHECK(test_file_equals(path, result == FileResult::Ok ? new_text : old_text));
        CHECK(attribute_equals(path, "user.comment", value) || result == FileResult::Ok);
    }
    CHECK(changed_mode_count <= 1);
    CHECK(unlink(test_c_string(path)) == 0);

    // A file that the owner may neither read nor write to is replaced when that is asked for, with
    // its permission bits; nothing can be read from it.
    String closed_path = test_path(&files, "closed.txt");
    CHECK(test_file_write(closed_path, old_text));
    CHECK(chmod(test_c_string(closed_path), 0000) == 0);
    old_identity = test_identity(closed_path);
    CHECK(save_text(closed_path, new_text, old_identity, false, &outcome) == FileResult::AccessDenied);
    CHECK(permission_bits(closed_path) == 0000 && test_identity(closed_path).inode == old_identity.inode);
    CHECK(save_text(closed_path, new_text, old_identity, true, &outcome) == FileResult::Ok);
    CHECK(permission_bits(closed_path) == 0000);
    CHECK(chmod(test_c_string(closed_path), 0600) == 0);
    CHECK(test_file_equals(closed_path, new_text));
    CHECK(test_directory_entry_count(files.directory) == 1);
    test_files_end(&files);
}

static uint32_t open_descriptor_count() {
    uint32_t count = 0;
    for (int32_t descriptor = 0; descriptor < 1024; descriptor += 1) {
        if (fcntl(descriptor, F_GETFD) != -1) count += 1;
    }
    return count;
}

// What a load that died between making a private copy and unlinking it left in the cache
// directory goes once it is older than a minute, and nothing else does.
static void test_private_copy_leftovers_are_removed() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    uint32_t descriptor_count = open_descriptor_count();
    String cache_directory = test_user_path(&files, "cache");

    CHECK(file_private_copy_remove_leftovers(nullptr) == FileResult::Ok);
    CHECK(!test_path_exists(cache_directory));

    CHECK(mkdir(test_c_string(cache_directory), 0700) == 0);
    const char *leftover_names[] = {"load-0123456789ABCDEF", "load-FFFFFFFFFFFFFFFF", "load-0000000000000000"};
    const char *other_names[] = {"load-0123456789abcdee",
                                 "load-0123456789ABCDE",
                                 "load-0123456789ABCDEF0",
                                 "load-0123456789ABCDEG",
                                 "load-",
                                 "xload-0123456789ABCDEF",
                                 "LOAD-1123456789ABCDEF",
                                 "other.bin"};
    constexpr uint32_t LEFTOVER_COUNT = sizeof(leftover_names) / sizeof(leftover_names[0]);
    constexpr uint32_t OTHER_COUNT = sizeof(other_names) / sizeof(other_names[0]);
    for (uint32_t index = 0; index < LEFTOVER_COUNT; index += 1) {
        CHECK(test_file_write(path_join(cache_directory, string_from_c_string(leftover_names[index]), &files.arena),
                              string_literal("x")));
    }
    for (uint32_t index = 0; index < OTHER_COUNT; index += 1) {
        CHECK(test_file_write(path_join(cache_directory, string_from_c_string(other_names[index]), &files.arena),
                              string_literal("x")));
    }
    // A directory and a symbolic link with the name of a private copy are none.
    String directory_path = path_join(cache_directory, string_literal("load-00000000000000AA"), &files.arena);
    String link_path = path_join(cache_directory, string_literal("load-00000000000000BB"), &files.arena);
    CHECK(mkdir(test_c_string(directory_path), 0700) == 0);
    CHECK(symlink("other.bin", test_c_string(link_path)) == 0);
    // A flag that a clone has from the file it was made from does not keep it.
    CHECK(chflags(test_c_string(path_join(cache_directory, string_from_c_string(leftover_names[0]), &files.arena)),
                  UF_IMMUTABLE) == 0);
    uint32_t entry_count = LEFTOVER_COUNT + OTHER_COUNT + 2;

    // Another editor may be between making and unlinking its private copy right now.
    CHECK(file_private_copy_remove_leftovers(nullptr) == FileResult::Ok);
    CHECK(test_directory_entry_count(cache_directory) == entry_count);
    file_fault_time_advance_seconds = FILE_PRIVATE_COPY_LEFTOVER_AGE_SECONDS - 5;
    CHECK(file_private_copy_remove_leftovers(nullptr) == FileResult::Ok);
    CHECK(test_directory_entry_count(cache_directory) == entry_count);

    file_fault_time_advance_seconds = FILE_PRIVATE_COPY_LEFTOVER_AGE_SECONDS + 5;
    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(file_private_copy_remove_leftovers(&control) == FileResult::Cancelled);
    CHECK(test_directory_entry_count(cache_directory) == entry_count);
    control.is_cancel_requested.store(false);
    CHECK(file_private_copy_remove_leftovers(&control) == FileResult::Ok);
    CHECK(test_directory_entry_count(cache_directory) == OTHER_COUNT + 2);
    for (uint32_t index = 0; index < OTHER_COUNT; index += 1) {
        CHECK(test_path_exists(path_join(cache_directory, string_from_c_string(other_names[index]), &files.arena)));
    }
    CHECK(test_path_exists(directory_path) && test_path_exists(link_path));

    // More leftovers than one pass over the directory takes.
    constexpr uint32_t MANY_COUNT = 1500;
    for (uint32_t index = 0; index < MANY_COUNT; index += 1) {
        StringBuilder name = string_builder_create(64, &files.arena);
        string_builder_append(&name, string_literal("load-"));
        string_builder_append_hexadecimal(&name, 0xABCDEF0000000000ull + index * 0x10001ull, 16);
        CHECK(test_file_write(path_join(cache_directory, string_builder_string(&name), &files.arena), {}));
    }
    CHECK(test_directory_entry_count(cache_directory) == OTHER_COUNT + 2 + MANY_COUNT);
    CHECK(file_private_copy_remove_leftovers(nullptr) == FileResult::Ok);
    CHECK(test_directory_entry_count(cache_directory) == OTHER_COUNT + 2);

    file_fault_time_advance_seconds = 0;
    CHECK(open_descriptor_count() == descriptor_count);
    test_files_end(&files);
}

// A directory that may be searched and written to but not read is no obstacle to any way of saving.
static void test_save_in_unreadable_directory() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    if (geteuid() == 0) {
        printf("test_save_in_unreadable_directory: the superuser reads every directory, not tested\n");
        test_files_end(&files);
        return;
    }
    String directory = test_path(&files, "unreadable");
    CHECK(mkdir(test_c_string(directory), 0700) == 0);
    String path = path_join(directory, string_literal("file.txt"), &files.arena);
    String read_only_path = path_join(directory, string_literal("read-only.txt"), &files.arena);
    String linked_path = path_join(directory, string_literal("linked.txt"), &files.arena);
    String other_link_path = test_path(&files, "other-link.txt");
    String written_path = path_join(directory, string_literal("made/below/settings.txt"), &files.arena);
    String old_text = string_literal("old text\n");
    String new_text = string_literal("new text, which is longer\n");
    CHECK(test_file_write(read_only_path, old_text) && chmod(test_c_string(read_only_path), 0444) == 0);
    CHECK(test_file_write(linked_path, old_text) && link(test_c_string(linked_path), test_c_string(other_link_path)) == 0);
    CHECK(chmod(test_c_string(directory), 0300) == 0);
    CHECK(opendir(test_c_string(directory)) == nullptr && errno == EACCES);
    uint32_t descriptor_count = open_descriptor_count();
    FileSaveOutcome outcome = {};

    CHECK(save_text(path, old_text, {}, false, &outcome) == FileResult::Ok);
    CHECK(test_file_equals(path, old_text));
    FileIdentity identity = test_identity(path);
    CHECK(test_identity_is_exactly(&outcome.identity, &identity));
    CHECK(save_text(path, new_text, identity, false, &outcome) == FileResult::Ok);
    CHECK(test_file_equals(path, new_text) && test_identity(path).inode != identity.inode);

    identity = test_identity(read_only_path);
    CHECK(save_text(read_only_path, new_text, identity, false, &outcome) == FileResult::AccessDenied);
    CHECK(save_text(read_only_path, new_text, identity, true, &outcome) == FileResult::Ok);
    CHECK(test_file_equals(read_only_path, new_text) && permission_bits(read_only_path) == 0444);

    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);
    identity = test_identity(linked_path);
    FileSaveRequest request = test_save_request(linked_path, &snapshot, identity);
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::NeedsInPlaceRewrite);
    CHECK(test_file_equals(linked_path, old_text));
    request.should_rewrite_in_place = true;
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    CHECK(test_file_equals(linked_path, new_text) && test_file_equals(other_link_path, new_text));
    CHECK(test_identity(linked_path).inode == identity.inode);

    CHECK(file_write_all(written_path, old_text) == FileResult::Ok);
    CHECK(file_write_all(written_path, new_text) == FileResult::Ok);
    CHECK(test_file_equals(written_path, new_text));

    CHECK(open_descriptor_count() == descriptor_count);
    CHECK(chmod(test_c_string(directory), 0700) == 0);
    CHECK(test_directory_entry_count(directory) == 4);
    test_files_end(&files);
}

// Watches the descriptors of this process for those of one file. The module shows no descriptor to
// its caller, so their flags are only seen from the side, by a thread that looks while a call runs.
struct DescriptorSampler {
    uint64_t device;
    uint64_t inode;
    pthread_t thread;
    std::atomic<bool> should_stop;
    // Read when the thread has ended.
    uint64_t sample_count;              // the passes that found the file open
    uint32_t last_non_blocking_count;   // its descriptors with O_NONBLOCK in the last of them
};

// The entry point the OS demands for a thread.
static void *descriptor_sampler_run(void *argument) {
    DescriptorSampler *sampler = (DescriptorSampler *)argument;
    while (!sampler->should_stop.load()) {
        uint32_t descriptor_count = 0;
        uint32_t non_blocking_count = 0;
        for (int32_t descriptor = 3; descriptor < 64; descriptor += 1) {
            struct stat status;
            if (fstat(descriptor, &status) != 0) continue;
            if ((uint64_t)(uint32_t)status.st_dev != sampler->device || status.st_ino != sampler->inode) continue;
            int32_t flags = fcntl(descriptor, F_GETFL);
            if (flags == -1) continue;
            descriptor_count += 1;
            non_blocking_count += (flags & O_NONBLOCK) != 0 ? 1 : 0;
        }
        if (descriptor_count > 0) {
            sampler->sample_count += 1;
            sampler->last_non_blocking_count = non_blocking_count;
        }
    }
    return nullptr;
}

static void descriptor_sampler_start(DescriptorSampler *sampler, String path) {
    FileIdentity identity = test_identity(path);
    sampler->device = identity.device;
    sampler->inode = identity.inode;
    sampler->should_stop.store(false);
    sampler->sample_count = 0;
    sampler->last_non_blocking_count = 0;
    CHECK(pthread_create(&sampler->thread, nullptr, descriptor_sampler_run, sampler) == 0);
}

// True when the file was seen open and, the last time it was, no descriptor of it had O_NONBLOCK.
static bool descriptor_sampler_stop(DescriptorSampler *sampler) {
    sampler->should_stop.store(true);
    CHECK(pthread_join(sampler->thread, nullptr) == 0);
    return sampler->sample_count > 0 && sampler->last_non_blocking_count == 0;
}

static bool sparse_file_create(String path, uint64_t size, String start) {
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (descriptor < 0) return false;
    bool is_made =
        ftruncate(descriptor, (off_t)size) == 0 && pwrite(descriptor, start.data, start.size, 0) == (ssize_t)start.size;
    close(descriptor);
    return is_made;
}

// O_NONBLOCK is for the open alone: a regular file is read and written with a descriptor that waits.
static void test_regular_files_are_read_blocking() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    DescriptorSampler sampler = {};
    String start = string_literal("the start of a large file\n");
    constexpr uint64_t TEXT_SIZE = 24ull << 20;
    uint8_t *text_bytes = arena_allocate(&files.arena, TEXT_SIZE, 1);
    CHECK(text_bytes != nullptr);
    memset(text_bytes, 'a', TEXT_SIZE);
    String text = {text_bytes, TEXT_SIZE};

    String path = test_path(&files, "read-into-memory.bin");
    CHECK(sparse_file_create(path, FILE_MEMORY_LOAD_SIZE_LIMIT, start));
    FileContent content = {};
    descriptor_sampler_start(&sampler, path);
    CHECK(file_load(path, UINT64_MAX, &content, nullptr) == FileResult::Ok);
    CHECK(descriptor_sampler_stop(&sampler));
    CHECK(!content.is_mapped && content.text.bytes.size == FILE_MEMORY_LOAD_SIZE_LIMIT);
    file_content_destroy(&content);

    path = test_path(&files, "copied.bin");
    CHECK(sparse_file_create(path, FILE_MEMORY_LOAD_SIZE_LIMIT + 4097, start));
    file_fault_is_clone_refused = true;
    descriptor_sampler_start(&sampler, path);
    CHECK(file_load(path, UINT64_MAX, &content, nullptr) == FileResult::Ok);
    CHECK(descriptor_sampler_stop(&sampler));
    file_fault_is_clone_refused = false;
    CHECK(content.is_mapped && content.text.bytes.size == FILE_MEMORY_LOAD_SIZE_LIMIT + 4097);
    file_content_destroy(&content);

    path = test_path(&files, "read-all.bin");
    CHECK(sparse_file_create(path, TEXT_SIZE, start));
    String read_content = {};
    uint64_t used_size = files.arena.used_size;
    descriptor_sampler_start(&sampler, path);
    CHECK(file_read_all(path, UINT64_MAX, &files.arena, &read_content) == FileResult::Ok);
    CHECK(descriptor_sampler_stop(&sampler));
    CHECK(read_content.size == TEXT_SIZE);
    arena_rewind(&files.arena, used_size);

    // The old file stays open while its replacement is written.
    FileSaveOutcome outcome = {};
    path = test_path(&files, "replaced.txt");
    CHECK(test_file_write(path, start));
    descriptor_sampler_start(&sampler, path);
    CHECK(save_text(path, text, test_identity(path), false, &outcome) == FileResult::Ok);
    CHECK(descriptor_sampler_stop(&sampler));
    CHECK(test_file_equals(path, text));

    path = test_path(&files, "rewritten.txt");
    CHECK(test_file_write(path, start));
    CHECK(link(test_c_string(path), test_c_string(test_path(&files, "rewritten-link.txt"))) == 0);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(text, &piece);
    FileSaveRequest request = test_save_request(path, &snapshot, test_identity(path));
    request.should_rewrite_in_place = true;
    descriptor_sampler_start(&sampler, path);
    CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
    CHECK(descriptor_sampler_stop(&sampler));
    CHECK(test_file_equals(path, text));
    test_files_end(&files);
}

// Whatever CX_USER_DIRECTORY looks like, the paths of the user directories are absolute and have
// single separators.
static void test_user_directory_paths_are_absolute() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    int32_t start_directory = open(".", O_RDONLY | O_DIRECTORY);
    CHECK(start_directory >= 0 && chdir(test_c_string(files.directory)) == 0);
    char working_directory[PATH_MAX];
    CHECK(getcwd(working_directory, sizeof(working_directory)) != nullptr);
    String expected =
        path_join(string_from_c_string(working_directory), string_literal("relative/user/settings"), &files.arena);
    String path = {};

    const char *relative_values[] = {"relative/user", "relative//user///", "./relative/./user/.", "relative/user/"};
    for (uint32_t index = 0; index < sizeof(relative_values) / sizeof(relative_values[0]); index += 1) {
        setenv("CX_USER_DIRECTORY", relative_values[index], 1);
        CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &path) == FileResult::Ok);
        CHECK(string_equals(path, expected));
    }
    CHECK(test_path_exists(expected) && test_directory_entry_count(files.directory) == 1);
    setenv("CX_USER_DIRECTORY", ".", 1);
    CHECK(user_directory_path(UserDirectory::Cache, &files.arena, &path) == FileResult::Ok);
    CHECK(string_equals(path, path_join(string_from_c_string(working_directory), string_literal("cache"), &files.arena)));

    // A recovery is offered under an absolute path as well.
    setenv("CX_USER_DIRECTORY", "relative/user", 1);
    String recovery_directory =
        path_join(string_from_c_string(working_directory), string_literal("relative/user/state/recovery"), &files.arena);
    CHECK(mkdir("relative/user/state", 0700) == 0 && mkdir("relative/user/state/recovery", 0700) == 0);
    CHECK(test_file_write(path_join(recovery_directory, string_literal("0123456789ABCDEF.content"), &files.arena),
                          string_literal("text")));
    CHECK(test_file_write(path_join(recovery_directory, string_literal("0123456789ABCDEF.path"), &files.arena),
                          string_literal("/a/file.txt")));
    FileRecovery *recoveries = nullptr;
    uint32_t recovery_count = 0;
    CHECK(file_recovery_list(10, &files.arena, &recoveries, &recovery_count) == FileResult::Ok && recovery_count == 1);
    if (recovery_count == 1) {
        CHECK(string_equals(recoveries[0].recovery_path,
                            path_join(recovery_directory, string_literal("0123456789ABCDEF.content"), &files.arena)));
    }

    // An absolute value with separators wherever one can stand.
    StringBuilder doubled = string_builder_create(2 * PATH_MAX, &files.arena);
    for (uint64_t offset = 0; offset < files.directory.size; offset += 1) {
        string_builder_append_byte(&doubled, files.directory.data[offset]);
        if (files.directory.data[offset] == '/') string_builder_append_byte(&doubled, '/');
    }
    string_builder_append(&doubled, string_literal("//deep///"));
    string_builder_append_byte(&doubled, 0);
    setenv("CX_USER_DIRECTORY", (const char *)doubled.data, 1);
    CHECK(user_directory_path(UserDirectory::State, &files.arena, &path) == FileResult::Ok);
    CHECK(string_equals(path, test_path(&files, "deep/state")));

    CHECK(fchdir(start_directory) == 0);
    close(start_directory);
    setenv("CX_USER_DIRECTORY", test_c_string(files.user_directory), 1);
    test_files_end(&files);
}

// The number of operations of a call that are no failure when the file system does not support
// them, but are one when it answers with a disk error. The call is file_write_all of `path` or an
// in-place rewrite of it; before each call the directory `made_directory` is removed again.
static uint32_t unsupported_operation_count(bool is_in_place_rewrite, String path, String made_directory) {
    String old_text = string_literal("old text\n");
    String new_text = string_literal("new text, which is longer\n");
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);
    uint32_t count = 0;
    uint64_t operation_count = 1;
    for (uint64_t operation_index = 0; operation_index < operation_count; operation_index += 1) {
        FileResult results[3];
        FileFaultKind kinds[3] = {FileFaultKind::None, FileFaultKind::Fail, FileFaultKind::Unsupported};
        for (uint32_t kind_index = 0; kind_index < 3; kind_index += 1) {
            test_directory_remove(made_directory);
            if (is_in_place_rewrite) {
                CHECK(test_file_write(path, old_text));
            } else {
                unlink(test_c_string(path));
            }
            FileSaveOutcome outcome = {};
            FileSaveRequest request =
                test_save_request(path, &snapshot, is_in_place_rewrite ? test_identity(path) : FileIdentity{});
            request.should_rewrite_in_place = true;
            file_fault = {kinds[kind_index], operation_index};
            results[kind_index] =
                is_in_place_rewrite ? file_save(&request, &outcome, nullptr) : file_write_all(path, new_text);
            file_fault = {};
            if (kind_index == 0) operation_count = file_fault_operation_count.load();
            // Whatever was not supported, a call that says Ok has written everything.
            if (results[kind_index] == FileResult::Ok) CHECK(test_file_equals(path, new_text));
            if (!is_in_place_rewrite && results[kind_index] != FileResult::Ok) CHECK(!test_path_exists(path));
        }
        CHECK(results[0] == FileResult::Ok);
        if (results[2] == FileResult::Ok && results[1] != FileResult::Ok) count += 1;
    }
    CHECK(operation_count > 5);
    return count;
}

// A file system that cannot force a directory to stable storage does not stand in the way of
// making directories; a disk error does.
static void test_directory_sync_may_be_unsupported() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);

    // One sync for every directory that file_write_all has to make.
    CHECK(mkdir(test_c_string(test_path(&files, "kept")), 0700) == 0);
    CHECK(unsupported_operation_count(false, test_path(&files, "kept/made/file.txt"), test_path(&files, "kept/made")) == 1);
    CHECK(unsupported_operation_count(false, test_path(&files, "kept/made/a/b/file.txt"), test_path(&files, "kept/made")) ==
          3);
    CHECK(unsupported_operation_count(false, test_path(&files, "kept/file.txt"), test_path(&files, "kept/made")) == 0);

    // An in-place rewrite makes the state directory and the recovery directory in it, and forces
    // the recovery directory to stable storage before it touches the file. The lock on the
    // recovery file is the fourth thing it can do without.
    String path = test_path(&files, "linked.txt");
    CHECK(test_file_write(path, string_literal("old text\n")));
    CHECK(link(test_c_string(path), test_c_string(test_path(&files, "other-link.txt"))) == 0);
    CHECK(unsupported_operation_count(true, path, test_user_path(&files, "state")) == 4);
    CHECK(unsupported_operation_count(true, path, test_user_path(&files, "state/recovery")) == 3);
    CHECK(unsupported_operation_count(true, path, test_user_path(&files, "missing")) == 2);
    test_files_end(&files);
}

// Adds files to a directory while the main thread lists it.
struct DirectoryFiller {
    String directory;       // immutable while the thread runs
    uint32_t file_count;    // how many files to make
    pthread_t thread;
    std::atomic<uint32_t> made_count;
    std::atomic<bool> is_done;
};

// The entry point the OS demands for a thread.
static void *directory_filler_run(void *argument) {
    DirectoryFiller *filler = (DirectoryFiller *)argument;
    int32_t directory_descriptor = open(test_c_string(filler->directory), O_RDONLY | O_DIRECTORY);
    for (uint32_t index = 0; index < filler->file_count && directory_descriptor >= 0; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "added-%u", index);
        int32_t descriptor = openat(directory_descriptor, name, O_WRONLY | O_CREAT, 0644);
        if (descriptor >= 0) close(descriptor);
        filler->made_count.store(index + 1);
    }
    if (directory_descriptor >= 0) close(directory_descriptor);
    filler->is_done.store(true);
    return nullptr;
}

// is_truncated says that entry_limit was reached. A directory that grows while it is listed is
// listed as it was at some moment of the call, and is not truncated.
static void test_directory_list_of_growing_directory() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    constexpr uint32_t OLD_COUNT = 300;
    constexpr uint32_t ADDED_COUNT = 6000;
    String directory = test_path(&files, "growing");
    CHECK(mkdir(test_c_string(directory), 0700) == 0);
    for (uint32_t index = 0; index < OLD_COUNT; index += 1) {
        StringBuilder name = string_builder_create(32, &files.arena);
        string_builder_append(&name, string_literal("old-"));
        string_builder_append_uint64(&name, index);
        CHECK(test_file_write(path_join(directory, string_builder_string(&name), &files.arena), {}));
    }

    DirectoryFiller filler = {};
    filler.directory = directory;
    filler.file_count = ADDED_COUNT;
    CHECK(pthread_create(&filler.thread, nullptr, directory_filler_run, &filler) == 0);
    uint32_t list_count = 0;
    uint32_t truncated_count = 0;
    uint32_t grown_count = 0;
    bool is_last = false;
    while (!is_last) {
        // One more listing when the directory has stopped growing.
        is_last = filler.is_done.load();
        uint64_t used_size = files.arena.used_size;
        uint32_t made_count_before = filler.made_count.load();
        DirectoryEntry *entries = nullptr;
        uint32_t entry_count = 0;
        bool is_truncated = true;
        CHECK(directory_list(directory, OLD_COUNT + ADDED_COUNT, &files.arena, &entries, &entry_count, &is_truncated) ==
              FileResult::Ok);
        uint32_t made_count_after = filler.made_count.load();
        list_count += 1;
        truncated_count += is_truncated ? 1 : 0;
        grown_count += made_count_after > made_count_before ? 1 : 0;
        // The file that is being made while made_count is read may be listed too.
        CHECK(entry_count >= OLD_COUNT + made_count_before && entry_count <= OLD_COUNT + made_count_after + 1);
        bool has_expected_entries = true;
        for (uint32_t index = 0; index < entry_count; index += 1) {
            bool is_expected = string_starts_with(entries[index].name, string_literal("old-")) ||
                               string_starts_with(entries[index].name, string_literal("added-"));
            has_expected_entries = has_expected_entries && is_expected && entries[index].kind == DirectoryEntryKind::File;
        }
        CHECK(has_expected_entries);
        if (is_last) CHECK(entry_count == OLD_COUNT + ADDED_COUNT);
        arena_rewind(&files.arena, used_size);
    }
    CHECK(pthread_join(filler.thread, nullptr) == 0);
    CHECK(truncated_count == 0);
    // The test is worth something only when the directory grew under some of the listings.
    CHECK(grown_count > 0 && list_count > 1);

    // The limit still cuts, at the limit and nowhere else.
    DirectoryEntry *entries = nullptr;
    uint32_t entry_count = 0;
    bool is_truncated = false;
    uint32_t total_count = OLD_COUNT + ADDED_COUNT;
    CHECK(directory_list(directory, total_count - 1, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == total_count - 1 && is_truncated);
    CHECK(directory_list(directory, total_count, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == total_count && !is_truncated);
    CHECK(directory_list(directory, UINT32_MAX, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
    CHECK(entry_count == total_count && !is_truncated);
    test_files_end(&files);
}

int main() {
    test_save_keeps_metadata_of_unreadable_file();
    test_private_copy_leftovers_are_removed();
    test_save_in_unreadable_directory();
    test_regular_files_are_read_blocking();
    test_user_directory_paths_are_absolute();
    test_directory_sync_may_be_unsupported();
    test_directory_list_of_growing_directory();
    return test_finish("file_points");
}
