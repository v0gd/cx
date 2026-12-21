#include "file_test_helpers.h"

#include <libproc.h>
#include <mach/mach.h>
#include <sys/acl.h>
#include <sys/resource.h>
#include <sys/xattr.h>

// Tests written by the reviewer of src/file, independent of test_file_load and test_file_save.

constexpr uint64_t TEST_ARENA_SIZE = 64ull << 20;

static uint32_t open_descriptor_count() {
    uint32_t count = 0;
    for (int32_t descriptor = 0; descriptor < 1024; descriptor += 1) {
        if (fcntl(descriptor, F_GETFD) != -1) count += 1;
    }
    return count;
}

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

static void shell_run(TestFiles *files, const char *command, String path) {
    StringBuilder builder = string_builder_create(PATH_MAX + 256, &files->arena);
    string_builder_append(&builder, string_from_c_string(command));
    string_builder_append(&builder, string_literal(" '"));
    string_builder_append(&builder, path);
    string_builder_append(&builder, string_literal("'"));
    CHECK(test_command_run(string_builder_string(&builder), &files->arena, 0, nullptr) == 0);
}

// What stands in the way of writing extended attributes on the old file (its permission bits, its
// access control list) must not keep the new file from getting them.
static void test_save_keeps_attributes_of_protected_files() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String value = string_literal("a comment that must survive");
    String new_text = string_literal("new text\n");
    FileSaveOutcome outcome = {};

    String read_only_path = test_path(&files, "read-only.txt");
    CHECK(test_file_write(read_only_path, string_literal("old text\n")));
    CHECK(setxattr(test_c_string(read_only_path), "user.comment", value.data, value.size, 0, 0) == 0);
    CHECK(chmod(test_c_string(read_only_path), 0444) == 0);
    uint32_t descriptor_count = open_descriptor_count();
    CHECK(save_text(read_only_path, new_text, test_identity(read_only_path), true, &outcome) == FileResult::Ok);
    CHECK(open_descriptor_count() == descriptor_count);
    CHECK(test_file_equals(read_only_path, new_text));
    CHECK((test_identity(read_only_path).mode & 07777) == 0444);
    CHECK(attribute_equals(read_only_path, "user.comment", value));

    String listed_path = test_path(&files, "listed.txt");
    CHECK(test_file_write(listed_path, string_literal("old text\n")));
    CHECK(setxattr(test_c_string(listed_path), "user.comment", value.data, value.size, 0, 0) == 0);
    shell_run(&files, "/bin/chmod +a 'everyone deny writeextattr'", listed_path);
    CHECK(save_text(listed_path, new_text, test_identity(listed_path), false, &outcome) == FileResult::Ok);
    CHECK(test_file_equals(listed_path, new_text));
    CHECK(attribute_equals(listed_path, "user.comment", value));
    acl_t list = acl_get_file(test_c_string(listed_path), ACL_TYPE_EXTENDED);
    CHECK(list != nullptr);
    if (list != nullptr) acl_free(list);

    CHECK(test_directory_entry_count(files.directory) == 2);
    test_files_end(&files);
}

static bool sparse_file_create(String path, uint64_t size, String start) {
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (descriptor < 0) return false;
    bool is_made = ftruncate(descriptor, (off_t)size) == 0 && pwrite(descriptor, start.data, start.size, 0) == (ssize_t)start.size;
    close(descriptor);
    return is_made;
}

// Whatever the large file carries that a clone inherits (an access control list that forbids
// removing it, flags, permission bits), nothing stays in the cache directory.
static void test_load_private_copy_of_protected_files() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String cache_directory = test_user_path(&files, "cache");
    String start = string_literal("the start of a large file\n");
    uint64_t size = FILE_MEMORY_LOAD_SIZE_LIMIT + 4097;
    const char *protections[] = {"/bin/chmod +a 'everyone deny delete'", "/bin/chmod +a 'everyone deny delete,writeattr,writesecurity'",
                                 "/usr/bin/chflags uchg", "/bin/chmod 0400"};
    for (uint32_t index = 0; index < sizeof(protections) / sizeof(protections[0]); index += 1) {
        String path = test_path(&files, "large.bin");
        CHECK(sparse_file_create(path, size, start));
        shell_run(&files, protections[index], path);
        uint32_t descriptor_count = open_descriptor_count();
        FileContent content = {};
        CHECK(file_load(path, UINT64_MAX, &content, nullptr) == FileResult::Ok);
        CHECK(content.is_mapped && content.text.bytes.size == size);
        CHECK(content.text.bytes.size >= start.size && memcmp(content.text.bytes.data, start.data, start.size) == 0);
        CHECK(test_directory_entry_count(cache_directory) == 0);
        file_content_destroy(&content);
        CHECK(open_descriptor_count() == descriptor_count);
        shell_run(&files, "/usr/bin/chflags nouchg", path);
        shell_run(&files, "/bin/chmod -N", path);
        CHECK(unlink(test_c_string(path)) == 0);
    }
    test_files_end(&files);
}

// Every operation of a save fails in turn. Whatever the save returns, it has closed every descriptor
// it opened, and a file it made writable for an in-place rewrite has its own permission bits back.
static uint64_t process_virtual_size() {
    mach_task_basic_info_data_t info = {};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return info.virtual_size;
}

// Every way a load, a read or a listing ends gives back its descriptors, and a destroyed content
// its memory.
static void test_load_leaks_nothing() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    constexpr uint64_t NO_LIMIT = UINT64_MAX;
    String small_path = test_path(&files, "small.txt");
    String memory_path = test_path(&files, "memory.txt");
    String mapped_path = test_path(&files, "mapped.txt");
    String converted_path = test_path(&files, "converted.txt");
    String pipe_path = test_path(&files, "pipe");
    String closed_path = test_path(&files, "closed.txt");
    String link_path = test_path(&files, "loop");
    CHECK(test_file_write(small_path, string_literal("0123456789")));
    CHECK(test_file_write(closed_path, string_literal("closed")) && chmod(test_c_string(closed_path), 0) == 0);
    CHECK(sparse_file_create(memory_path, 48ull << 20, string_literal("memory")));
    CHECK(sparse_file_create(converted_path, 1ull << 20, string_literal("\xFF\xFE" "a\0")));
    CHECK(sparse_file_create(mapped_path, FILE_MEMORY_LOAD_SIZE_LIMIT + 4097, string_literal("mapped")));
    CHECK(mkfifo(test_c_string(pipe_path), 0644) == 0);
    CHECK(symlink("loop", test_c_string(link_path)) == 0);
    uint32_t descriptor_count = open_descriptor_count();

    FileContent content = {};
    JobControl cancelled_control = {};
    cancelled_control.is_cancel_requested.store(true);
    CHECK(file_load(test_path(&files, "missing.txt"), NO_LIMIT, &content, nullptr) == FileResult::NotFound);
    CHECK(file_load(files.directory, NO_LIMIT, &content, nullptr) == FileResult::IsDirectory);
    CHECK(file_load(pipe_path, NO_LIMIT, &content, nullptr) == FileResult::NotRegularFile);
    CHECK(file_load(string_literal("/dev/null"), NO_LIMIT, &content, nullptr) == FileResult::NotRegularFile);
    CHECK(file_load(link_path, NO_LIMIT, &content, nullptr) != FileResult::Ok);
    CHECK(file_load(small_path, 9, &content, nullptr) == FileResult::TooLarge);
    CHECK(file_load(mapped_path, FILE_MEMORY_LOAD_SIZE_LIMIT + 4096, &content, nullptr) == FileResult::TooLarge);
    CHECK(file_load(small_path, NO_LIMIT, &content, &cancelled_control) == FileResult::Cancelled);
    CHECK(file_load(mapped_path, NO_LIMIT, &content, &cancelled_control) == FileResult::Cancelled);
    if (geteuid() != 0) CHECK(file_load(closed_path, NO_LIMIT, &content, nullptr) == FileResult::AccessDenied);
    CHECK(content.memory == nullptr && content.memory_size == 0 && content.text.bytes.data == nullptr);
    CHECK(open_descriptor_count() == descriptor_count);

    // A private copy that has nowhere to go: the user directory lies below a file.
    String blocked_user_directory = path_join(small_path, string_literal("user"), &files.arena);
    setenv("CX_USER_DIRECTORY", test_c_string(blocked_user_directory), 1);
    for (uint32_t refusal_index = 0; refusal_index < 2; refusal_index += 1) {
        file_fault_is_clone_refused = refusal_index == 1;
        FileResult result = file_load(mapped_path, NO_LIMIT, &content, nullptr);
        file_fault_is_clone_refused = false;
        CHECK(result != FileResult::Ok && content.memory == nullptr && content.text.bytes.data == nullptr);
    }
    CHECK(file_load(memory_path, NO_LIMIT, &content, nullptr) == FileResult::Ok);
    file_content_destroy(&content);
    setenv("CX_USER_DIRECTORY", test_c_string(files.user_directory), 1);
    CHECK(open_descriptor_count() == descriptor_count);

    // Loads that succeed, each way a file is held.
    uint64_t virtual_size = process_virtual_size();
    for (uint32_t round_index = 0; round_index < 8; round_index += 1) {
        file_fault_is_clone_refused = round_index % 2 == 1;
        CHECK(file_load(mapped_path, NO_LIMIT, &content, nullptr) == FileResult::Ok);
        CHECK(content.is_mapped && content.text.bytes.size == FILE_MEMORY_LOAD_SIZE_LIMIT + 4097);
        file_content_destroy(&content);
        file_fault_is_clone_refused = false;
        CHECK(content.memory == nullptr && content.memory_size == 0 && !content.is_mapped && !content.identity.is_present);
        CHECK(file_load(memory_path, NO_LIMIT, &content, nullptr) == FileResult::Ok);
        CHECK(!content.is_mapped && content.text.bytes.size == 48ull << 20);
        file_content_destroy(&content);
        CHECK(file_load(converted_path, NO_LIMIT, &content, nullptr) == FileResult::Ok);
        CHECK(!content.is_mapped && content.text.encoding == FileEncoding::Utf16LittleEndian);
        file_content_destroy(&content);
        file_content_destroy(&content);
    }
    CHECK(open_descriptor_count() == descriptor_count);
    // Eight rounds that kept either of the large files would hold 384 MB or more.
    uint64_t virtual_size_now = process_virtual_size();
    CHECK(virtual_size != 0 && virtual_size_now < virtual_size + (256ull << 20));

    // The small-file helpers and the listings, with arenas that are too small.
    Arena small_arena = arena_create(4096);
    uint64_t small_arena_used_size = small_arena.reserved_size - 6;
    CHECK(arena_allocate(&small_arena, small_arena_used_size, 1) != nullptr);
    String read_content = string_literal("untouched");
    CHECK(file_read_all(small_path, 9, &files.arena, &read_content) == FileResult::TooLarge);
    CHECK(file_read_all(small_path, 100, &small_arena, &read_content) == FileResult::ArenaFull);
    CHECK(file_read_all(files.directory, 100, &files.arena, &read_content) == FileResult::IsDirectory);
    CHECK(file_read_all(pipe_path, 100, &files.arena, &read_content) == FileResult::NotRegularFile);
    CHECK(file_read_all(test_path(&files, "missing.txt"), 100, &files.arena, &read_content) == FileResult::NotFound);
    CHECK(small_arena.used_size == small_arena_used_size);
    CHECK(file_read_all(small_path, 10, &files.arena, &read_content) == FileResult::Ok);
    CHECK(string_equals(read_content, string_literal("0123456789")));
    FileIdentity identity = {};
    CHECK(file_identity_read(link_path, &identity) != FileResult::Ok || !identity.is_present);
    CHECK(file_identity_read(small_path, &identity) == FileResult::Ok && identity.is_present && identity.size == 10);
    CHECK(open_descriptor_count() == descriptor_count);
    arena_destroy(&small_arena);

    CHECK(chmod(test_c_string(closed_path), 0644) == 0);
    CHECK(test_directory_entry_count(test_user_path(&files, "cache")) == 0);
    test_files_end(&files);
}

static void test_save_failures_leak_nothing() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "document.txt");
    String link_path = test_path(&files, "second-name.txt");
    String old_text = string_literal("the old text, which is the longer one of the two\n");
    String new_text = string_literal("the new text\n");
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);

    // 0: a new file, 1: a replacement of a file with a list and attributes, 2: an in-place rewrite
    // of a read-only file with two names, 3: file_write_all into directories that are missing.
    for (uint32_t kind = 0; kind < 4; kind += 1) {
        uint64_t operation_count = 1;
        uint64_t incomplete_count = 0;
        for (uint64_t operation_index = 0; operation_index <= operation_count; operation_index += 1) {
            uint64_t failure_count_before = test_failure_count;
            test_directory_remove(files.directory);
            test_directory_remove(test_user_path(&files, "state"));
            CHECK(mkdir(test_c_string(files.directory), 0700) == 0);
            uint32_t old_mode = 0;
            if (kind == 1 || kind == 2) {
                CHECK(test_file_write(path, old_text));
                CHECK(setxattr(test_c_string(path), "user.comment", "kept", 4, 0, 0) == 0);
                shell_run(&files, "/bin/chmod +a 'everyone allow read'", path);
                old_mode = kind == 2 ? 0444 : 0640;
                CHECK(chmod(test_c_string(path), (mode_t)old_mode) == 0);
            }
            if (kind == 2) CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
            FileIdentity old_identity = test_identity(path);
            FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
            request.should_rewrite_in_place = kind == 2;
            request.should_replace_read_only_file = kind == 2;
            String nested_path = test_path(&files, "made/on/the/way/settings.txt");

            uint32_t descriptor_count = open_descriptor_count();
            // The first pass has no fault and counts the operations.
            if (operation_index > 0) file_fault = {FileFaultKind::Fail, operation_index - 1};
            FileSaveOutcome outcome = {};
            FileResult result = kind == 3 ? file_write_all(nested_path, new_text) : file_save(&request, &outcome, nullptr);
            file_fault = {};
            if (operation_index == 0) {
                CHECK(result == FileResult::Ok);
                operation_count = file_fault_operation_count.load();
                CHECK(operation_count > 5 && operation_count < 200);
            }
            CHECK(open_descriptor_count() == descriptor_count);
            String name;
            CHECK(test_directory_find(&files, files.directory, ".cx-save-", &name) == 0);
            if (kind == 1 || kind == 2) {
                FileIdentity identity_now = test_identity(path);
                if (result == FileResult::InPlaceRewriteIncomplete) incomplete_count += 1;
                if (result != FileResult::Ok && result != FileResult::InPlaceRewriteIncomplete) {
                    CHECK(test_file_equals(path, old_text) && test_identity_is_exactly(&identity_now, &old_identity));
                }
                // An operation that hands on or restores the bits may itself be the one that fails.
                if (operation_index == 0) CHECK((identity_now.mode & 07777) == old_mode);
            }
            if (test_failure_count != failure_count_before) {
                fprintf(stderr, "  kind %u, operation %llu of %llu, result %u\n", kind, (unsigned long long)operation_index,
                        (unsigned long long)operation_count, (uint32_t)result);
            }
        }
        CHECK((incomplete_count > 0) == (kind == 2));
    }
    test_files_end(&files);
}

static void test_path_resolve_spells_every_component() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    // "Ä" decomposed in a directory name and in a file name, asked for precomposed and in the other case.
    String directory = test_path(&files, "A\xCC\x88 Dir");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    String path = path_join(directory, string_literal("File A\xCC\x88.TXT"), &files.arena);
    CHECK(test_file_write(path, string_literal("x")));
    String asked = test_path(&files, "\xC3\xA4 dir/../\xC3\xA4 DIR/./file \xC3\xA4.txt");
    String resolved = {};
    FileResult result = file_path_resolve(asked, &files.arena, &resolved);
    if (result == FileResult::Ok) {
        // What readdir() says the two are called is the spelling on disk.
        DirectoryEntry *entries = nullptr;
        uint32_t entry_count = 0;
        bool is_truncated = false;
        CHECK(directory_list(files.directory, 10, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
        CHECK(entry_count == 1 && !is_truncated);
        String stored_directory = path_join(files.directory, entries[0].name, &files.arena);
        CHECK(directory_list(stored_directory, 10, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
        CHECK(entry_count == 1 && entries[0].kind == DirectoryEntryKind::File && !entries[0].is_symbolic_link);
        CHECK(string_equals(resolved, path_join(stored_directory, entries[0].name, &files.arena)));
    } else {
        // A volume that tells the two spellings apart has no such file.
        CHECK(result == FileResult::NotFound);
    }
    // A path that does not fit, and an arena that is full.
    uint8_t long_path[PATH_MAX + 10];
    memset(long_path, 'a', sizeof(long_path));
    long_path[0] = '/';
    CHECK(file_path_resolve({long_path, PATH_MAX}, &files.arena, &resolved) == FileResult::NotFound);
    CHECK(file_path_resolve({long_path, PATH_MAX - 1}, &files.arena, &resolved) != FileResult::Ok);
    Arena full_arena = arena_create(1);
    CHECK(arena_allocate(&full_arena, full_arena.reserved_size - 4, 1) != nullptr);
    uint64_t used_size = full_arena.used_size;
    CHECK(file_path_resolve(path, &full_arena, &resolved) == FileResult::ArenaFull);
    CHECK(resolved.data == nullptr && full_arena.used_size == used_size);
    arena_destroy(&full_arena);
    test_files_end(&files);
}

static void test_directory_list_limits() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    const char *names[] = {"plain", "with space", "new\nline", "\xFF\xFEinvalid", "-rf", "*", ".hidden", "\xE6\x97\xA5"};
    constexpr uint32_t NAME_COUNT = sizeof(names) / sizeof(names[0]);
    uint32_t made_count = 0;
    bool is_made[NAME_COUNT];
    for (uint32_t index = 0; index < NAME_COUNT; index += 1) {
        // Not every volume takes every name.
        is_made[index] = test_file_write(test_path(&files, names[index]), string_literal("x"));
        made_count += is_made[index] ? 1 : 0;
    }
    CHECK(made_count >= 6);
    DirectoryEntry *entries = nullptr;
    uint32_t entry_count = 7;
    bool is_truncated = true;
    uint32_t descriptor_count = open_descriptor_count();
    for (uint32_t entry_limit = 0; entry_limit <= made_count + 1; entry_limit += 1) {
        uint64_t used_size = files.arena.used_size;
        CHECK(directory_list(files.directory, entry_limit, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::Ok);
        CHECK(entry_count == minimum(entry_limit, made_count) && is_truncated == (entry_limit < made_count));
        for (uint32_t index = 0; index < entry_count; index += 1) {
            bool is_known = false;
            for (uint32_t name_index = 0; name_index < NAME_COUNT; name_index += 1) {
                is_known = is_known || (is_made[name_index] && string_equals(entries[index].name, string_from_c_string(names[name_index])));
            }
            CHECK(is_known && entries[index].kind == DirectoryEntryKind::File && entries[index].name.data[entries[index].name.size] == 0);
            for (uint32_t other_index = 0; other_index < index; other_index += 1) {
                CHECK(!string_equals(entries[index].name, entries[other_index].name));
            }
        }
        arena_rewind(&files.arena, used_size);
    }
    // Every arena that is too small for the complete list is left as it was.
    for (uint64_t room_size = 0; room_size < made_count * sizeof(DirectoryEntry) + 64; room_size += 8) {
        Arena small_arena = arena_create(1);
        CHECK(arena_allocate(&small_arena, small_arena.reserved_size - room_size, 1) != nullptr);
        uint64_t used_size = small_arena.used_size;
        FileResult result = directory_list(files.directory, 100, &small_arena, &entries, &entry_count, &is_truncated);
        CHECK(result == FileResult::ArenaFull || (result == FileResult::Ok && entry_count == made_count));
        if (result == FileResult::ArenaFull) CHECK(small_arena.used_size == used_size && entries == nullptr && entry_count == 0 && !is_truncated);
        arena_destroy(&small_arena);
    }
    CHECK(directory_list(test_path(&files, "plain"), 10, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::NotFound);
    CHECK(directory_list(test_path(&files, "missing"), 10, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::NotFound);
    CHECK(directory_list({}, 10, &files.arena, &entries, &entry_count, &is_truncated) == FileResult::NotFound);
    CHECK(open_descriptor_count() == descriptor_count);
    test_files_end(&files);
}

static void test_user_directory_overrides() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = {};
    uint32_t descriptor_count = open_descriptor_count();

    // An override that does not fit, with and without the name of the directory behind it.
    char long_override[PATH_MAX + 1];
    for (uint64_t size = PATH_MAX - 12; size <= PATH_MAX; size += 1) {
        memset(long_override, 'a', size);
        long_override[0] = '/';
        long_override[size] = 0;
        setenv("CX_USER_DIRECTORY", long_override, 1);
        CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &path) != FileResult::Ok && path.data == nullptr);
        FileRecovery *recoveries = nullptr;
        uint32_t recovery_count = 0;
        file_recovery_list(10, &files.arena, &recoveries, &recovery_count);
        CHECK(recovery_count == 0);
    }
    // A file on the way, and a link that leads nowhere.
    CHECK(test_file_write(test_path(&files, "file"), string_literal("x")));
    setenv("CX_USER_DIRECTORY", test_c_string(test_path(&files, "file/below")), 1);
    CHECK(user_directory_path(UserDirectory::State, &files.arena, &path) == FileResult::NotFound);
    CHECK(symlink("nowhere", test_c_string(test_path(&files, "dangling"))) == 0);
    setenv("CX_USER_DIRECTORY", test_c_string(test_path(&files, "dangling")), 1);
    CHECK(user_directory_path(UserDirectory::Cache, &files.arena, &path) != FileResult::Ok);
    CHECK(test_directory_entry_count(files.directory) == 2);
    // A link to a directory is followed, and separators at the end do not count.
    CHECK(mkdir(test_c_string(test_path(&files, "real")), 0700) == 0);
    CHECK(symlink("real", test_c_string(test_path(&files, "link"))) == 0);
    setenv("CX_USER_DIRECTORY", test_c_string(test_path(&files, "link///")), 1);
    CHECK(user_directory_path(UserDirectory::Cache, &files.arena, &path) == FileResult::Ok);
    CHECK(string_equals(path, test_path(&files, "link/cache")));
    CHECK(test_path_exists(test_path(&files, "real/cache")));
    // An arena that is full: the directory may be made, the arena is as it was.
    Arena full_arena = arena_create(1);
    CHECK(arena_allocate(&full_arena, full_arena.reserved_size - 4, 1) != nullptr);
    uint64_t used_size = full_arena.used_size;
    CHECK(user_directory_path(UserDirectory::Settings, &full_arena, &path) == FileResult::ArenaFull);
    CHECK(path.data == nullptr && full_arena.used_size == used_size);
    arena_destroy(&full_arena);
    CHECK(open_descriptor_count() == descriptor_count);

    setenv("CX_USER_DIRECTORY", test_c_string(files.user_directory), 1);
    test_files_end(&files);
}

static bool file_fill(String path, uint64_t size) {
    int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (descriptor < 0) return false;
    constexpr uint64_t BLOCK_SIZE = 1ull << 20;
    uint8_t *block = memory_reserve(BLOCK_SIZE);
    memset(block, 'f', BLOCK_SIZE);
    uint64_t written_size = 0;
    while (written_size < size) {
        ssize_t result = write(descriptor, block, minimum(BLOCK_SIZE, size - written_size));
        if (result <= 0) break;
        written_size += (uint64_t)result;
    }
    memory_release(block, BLOCK_SIZE);
    bool is_synced = fcntl(descriptor, F_FULLFSYNC) == 0;
    close(descriptor);
    return written_size == size && is_synced;
}

// The recovery file of an in-place rewrite lies on the volume of the file and takes the room the
// rewrite itself may need: the rewrite is refused before the first byte of the file is overwritten.
// Needs a small volume, so it runs only with CX_TEST_DISK_IMAGES.
static void test_in_place_rewrite_counts_recovery_file() {
    if (!test_disk_images_are_requested()) return;
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    TestVolume volume;
    bool is_attached = test_volume_attach(&files, "HFS+", 100, &volume);
    CHECK(is_attached);
    if (is_attached) {
        String user_directory = path_join(volume.path, string_literal("user"), &files.arena);
        setenv("CX_USER_DIRECTORY", test_c_string(user_directory), 1);
        String path = path_join(volume.path, string_literal("document.txt"), &files.arena);
        String link_path = path_join(volume.path, string_literal("second-name.txt"), &files.arena);
        String filler_path = path_join(volume.path, string_literal("filler"), &files.arena);
        constexpr uint64_t TEXT_SIZE = 12ull << 20;
        uint64_t seed = 0xF2EE;
        String old_text = test_random_bytes(&files.arena, TEXT_SIZE, &seed);
        String new_text = test_random_bytes(&files.arena, TEXT_SIZE, &seed);
        CHECK(test_file_write(path, old_text) && link(test_c_string(path), test_c_string(link_path)) == 0);
        // Room for the new text once and a half: enough when asked before the recovery file is
        // written, not enough behind it.
        uint64_t free_size = test_volume_free_size(volume.path);
        CHECK(free_size > 3 * TEXT_SIZE);
        CHECK(file_fill(filler_path, free_size - TEXT_SIZE - TEXT_SIZE / 2));
        free_size = test_volume_free_size(volume.path);
        CHECK(free_size >= TEXT_SIZE && free_size < 2 * TEXT_SIZE);

        Piece piece;
        DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);
        FileIdentity old_identity = test_identity(path);
        FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
        request.should_rewrite_in_place = true;
        FileSaveOutcome outcome = {};
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::NoSpace);
        FileIdentity identity_now = test_identity(path);
        CHECK(test_identity_is_exactly(&identity_now, &old_identity) && test_file_equals(path, old_text));
        CHECK(test_directory_entry_count(path_join(user_directory, string_literal("state/recovery"), &files.arena)) == 0);

        CHECK(unlink(test_c_string(filler_path)) == 0);
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        CHECK(test_file_equals(path, new_text) && test_file_equals(link_path, new_text));
        setenv("CX_USER_DIRECTORY", test_c_string(files.user_directory), 1);
        CHECK(test_volume_detach(&files, &volume));
    }
    test_files_end(&files);
}

// FAT and exFAT number an empty file by the place of its directory entry, so the rename that puts
// the temporary file in place gives it another inode number: the identity a save reports is the
// one the file has under its own name, or the next save would find the file changed on disk.
// Runs only with CX_TEST_DISK_IMAGES.
static void test_save_identity_survives_rename() {
    if (!test_disk_images_are_requested()) return;
    static const char *const FILE_SYSTEMS[] = {"ExFAT", "MS-DOS FAT32"};
    for (uint32_t file_system_index = 0; file_system_index < 2; file_system_index += 1) {
        uint64_t failure_count_before = test_failure_count;
        TestFiles files;
        test_files_begin(&files, TEST_ARENA_SIZE);
        TestVolume volume;
        bool is_attached = test_volume_attach(&files, FILE_SYSTEMS[file_system_index], 100, &volume);
        CHECK(is_attached);
        if (is_attached) {
            String path = path_join(volume.path, string_literal("document.txt"), &files.arena);
            uint64_t seed = 0xFA7;
            static const uint64_t SIZES[] = {0, 13, 0, 0, 5000, 0};
            FileIdentity identity = {};
            for (uint32_t save_index = 0; save_index < sizeof(SIZES) / sizeof(SIZES[0]); save_index += 1) {
                String text = test_random_bytes(&files.arena, SIZES[save_index], &seed);
                Piece piece;
                DocumentSnapshot snapshot = test_snapshot_of_bytes(text, &piece);
                FileSaveRequest request = test_save_request(path, &snapshot, identity);
                FileSaveOutcome outcome = {};
                CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
                FileIdentity identity_now = test_identity(path);
                CHECK(test_identity_is_exactly(&outcome.identity, &identity_now));
                CHECK(test_file_equals(path, text));
                identity = outcome.identity;
            }
            CHECK(test_volume_detach(&files, &volume));
        }
        test_files_end(&files);
        if (test_failure_count != failure_count_before) fprintf(stderr, "  on %s\n", FILE_SYSTEMS[file_system_index]);
    }
}

enum struct RewriteDisturbance : uint8_t {
    Append,
    Replace,
    Remove,
};

// Another thread that changes the file as soon as the save has begun to move bytes.
struct RewriteDisturber {
    JobControl *control;
    String path;
    String other_path;
    RewriteDisturbance kind;
    std::atomic<bool> is_running;
    std::atomic<bool> should_stop;
    std::atomic<bool> has_acted;
    std::atomic<uint64_t> done_size_after_action;
};

// The entry point the OS demands for a thread.
static void *rewrite_disturber_run(void *argument) {
    RewriteDisturber *disturber = (RewriteDisturber *)argument;
    disturber->is_running.store(true);
    while (!disturber->should_stop.load()) {
        if (disturber->control->done_size.load() == 0) continue;
        bool is_done = false;
        if (disturber->kind == RewriteDisturbance::Append) {
            int32_t descriptor = open(test_c_string(disturber->path), O_WRONLY | O_APPEND);
            is_done = descriptor >= 0 && write(descriptor, "+", 1) == 1;
            close(descriptor);
        } else if (disturber->kind == RewriteDisturbance::Replace) {
            is_done = test_file_write(disturber->other_path, string_literal("REPLACED")) &&
                      rename(test_c_string(disturber->other_path), test_c_string(disturber->path)) == 0;
        } else {
            is_done = unlink(test_c_string(disturber->path)) == 0;
        }
        disturber->done_size_after_action.store(disturber->control->done_size.load());
        disturber->has_acted.store(is_done);
        break;
    }
    return nullptr;
}

// An in-place rewrite spends as long on its recovery file as the document is large. The file is
// compared with what was expected once more behind that, directly before its first byte is
// overwritten: a file that changed in between is not overwritten, and a path that leads to another
// file now is never written through.
static void test_in_place_rewrite_checks_again() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "document.txt");
    String link_path = test_path(&files, "second-name.txt");
    String other_path = test_path(&files, "other.tmp");
    String recovery_directory = test_user_path(&files, "state/recovery");
    String old_text = string_literal("the old text\n");
    uint64_t size = (memory_is_guarded() ? 8ull : 16ull) << 20;
    uint8_t *memory = memory_reserve(size);
    memset(memory, 'n', size);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes({memory, size}, &piece);

    static const RewriteDisturbance KINDS[] = {RewriteDisturbance::Append, RewriteDisturbance::Replace, RewriteDisturbance::Remove};
    for (uint32_t case_index = 0; case_index < 6; case_index += 1) {
        uint64_t failure_count_before = test_failure_count;
        RewriteDisturbance kind = KINDS[case_index / 2];
        bool should_overwrite = case_index % 2 == 1;
        bool has_met_the_window = false;
        for (uint32_t run_index = 0; run_index < 20 && !has_met_the_window; run_index += 1) {
            unlink(test_c_string(path));
            unlink(test_c_string(link_path));
            CHECK(test_file_write(path, old_text) && link(test_c_string(path), test_c_string(link_path)) == 0);
            FileIdentity old_identity = test_identity(path);
            JobControl control = {};
            RewriteDisturber disturber = {};
            disturber.control = &control;
            disturber.path = path;
            disturber.other_path = other_path;
            disturber.kind = kind;
            pthread_t thread;
            int32_t thread_result = pthread_create(&thread, nullptr, rewrite_disturber_run, &disturber);
            ASSERT(thread_result == 0);
            while (!disturber.is_running.load()) {
            }
            FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
            request.should_rewrite_in_place = true;
            request.should_overwrite_changed_file = should_overwrite;
            FileSaveOutcome outcome = {};
            FileResult result = file_save(&request, &outcome, &control);
            disturber.should_stop.store(true);
            pthread_join(thread, nullptr);

            // Only a change that was complete while the recovery file was still being written or
            // read back is known to have come before the first overwritten byte.
            if (!disturber.has_acted.load() || disturber.done_size_after_action.load() >= 2 * size) continue;
            has_met_the_window = true;
            CHECK(test_directory_entry_count(recovery_directory) == 0);
            if (kind == RewriteDisturbance::Append && should_overwrite) {
                CHECK(result == FileResult::Ok);
                CHECK(test_file_equals(path, {memory, size}) && test_file_equals(link_path, {memory, size}));
                continue;
            }
            CHECK(result == FileResult::ChangedOnDisk);
            CHECK(!outcome.identity.is_present && !outcome.has_changed_owner);
            if (kind == RewriteDisturbance::Append) {
                CHECK(test_file_equals(path, string_literal("the old text\n+")));
                CHECK(test_file_equals(link_path, string_literal("the old text\n+")));
            } else {
                // The old file lives on under its other name, untouched.
                CHECK(test_file_equals(link_path, old_text));
                if (kind == RewriteDisturbance::Replace) CHECK(test_file_equals(path, string_literal("REPLACED")));
                if (kind == RewriteDisturbance::Remove) CHECK(!test_path_exists(path));
            }
        }
        CHECK(has_met_the_window);
        if (test_failure_count != failure_count_before) {
            fprintf(stderr, "  disturbance %u, overwrite %u\n", (uint32_t)kind, (uint32_t)should_overwrite);
        }
    }
    memory_release(memory, size);
    test_files_end(&files);
}

// Another thread that asks for the save to be cancelled when it sees what the save does only after
// it has written and read back everything: a file in `directory` whose name has this prefix and
// suffix, with other permission bits than `first_mode` (0: with any).
struct LateCanceller {
    JobControl *control;
    String directory;
    const char *name_prefix;
    const char *name_suffix;
    uint32_t first_mode;
    std::atomic<bool> is_running;
    std::atomic<bool> should_stop;
};

// The entry point the OS demands for a thread.
static void *late_canceller_run(void *argument) {
    LateCanceller *canceller = (LateCanceller *)argument;
    uint64_t prefix_size = strlen(canceller->name_prefix);
    uint64_t suffix_size = strlen(canceller->name_suffix);
    char watched_path[PATH_MAX] = {};
    canceller->is_running.store(true);
    while (!canceller->should_stop.load()) {
        if (watched_path[0] == 0) {
            DIR *directory = opendir(test_c_string(canceller->directory));
            if (directory == nullptr) continue;
            for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
                uint64_t name_size = strlen(entry->d_name);
                if (name_size < prefix_size + suffix_size || strncmp(entry->d_name, canceller->name_prefix, prefix_size) != 0) continue;
                if (strcmp(entry->d_name + name_size - suffix_size, canceller->name_suffix) != 0) continue;
                snprintf(watched_path, sizeof(watched_path), "%s/%s", test_c_string(canceller->directory), entry->d_name);
            }
            closedir(directory);
            continue;
        }
        struct stat status;
        if (lstat(watched_path, &status) != 0 || (status.st_mode & 0777) == canceller->first_mode) continue;
        canceller->control->is_cancel_requested.store(true);
        break;
    }
    return nullptr;
}

// A cancel request that comes when everything is written and read back, but before the point of
// no return, still cancels: the old file stays and nothing is left behind. A replacement is caught
// when its temporary file has got the permission bits of the old file (step 4), an in-place rewrite
// when the record of its path is there (the end of step b).
static void test_save_cancelled_at_the_last_moment() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "document.txt");
    String link_path = test_path(&files, "second-name.txt");
    String recovery_directory = test_user_path(&files, "state/recovery");
    uint64_t seed = 0x1A7E;
    constexpr uint64_t TEXT_SIZE = 300000;
    String old_text = test_random_bytes(&files.arena, 1000, &seed);
    String new_text = test_random_bytes(&files.arena, TEXT_SIZE, &seed);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);
    CHECK(mkdir(test_c_string(test_user_path(&files, "state")), 0700) == 0 && mkdir(test_c_string(recovery_directory), 0700) == 0);

    for (uint32_t in_place_index = 0; in_place_index < 2; in_place_index += 1) {
        bool is_in_place = in_place_index == 1;
        bool has_been_cancelled = false;
        for (uint32_t run_index = 0; run_index < 20 && !has_been_cancelled; run_index += 1) {
            unlink(test_c_string(path));
            unlink(test_c_string(link_path));
            CHECK(test_file_write(path, old_text) && chmod(test_c_string(path), 0640) == 0);
            if (is_in_place) CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
            FileIdentity old_identity = test_identity(path);
            JobControl control = {};
            LateCanceller canceller = {};
            canceller.control = &control;
            canceller.directory = is_in_place ? recovery_directory : files.directory;
            canceller.name_prefix = is_in_place ? "" : ".cx-save-";
            canceller.name_suffix = is_in_place ? ".path" : "";
            canceller.first_mode = is_in_place ? 0 : 0600;
            pthread_t thread;
            int32_t thread_result = pthread_create(&thread, nullptr, late_canceller_run, &canceller);
            ASSERT(thread_result == 0);
            while (!canceller.is_running.load()) {
            }
            FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
            request.should_rewrite_in_place = is_in_place;
            FileSaveOutcome outcome = {};
            FileResult result = file_save(&request, &outcome, &control);
            canceller.should_stop.store(true);
            pthread_join(thread, nullptr);

            CHECK(result == FileResult::Cancelled || result == FileResult::Ok);
            CHECK(test_directory_entry_count(files.directory) == (is_in_place ? 2u : 1u));
            CHECK(test_directory_entry_count(recovery_directory) == 0);
            if (result != FileResult::Cancelled) {
                CHECK(test_file_equals(path, new_text));
                continue;
            }
            has_been_cancelled = true;
            FileIdentity identity_now = test_identity(path);
            CHECK(test_identity_is_exactly(&identity_now, &old_identity) && test_file_equals(path, old_text));
            CHECK(!outcome.identity.is_present && control.done_size.load() == 2 * TEXT_SIZE);
        }
        CHECK(has_been_cancelled);
    }
    test_files_end(&files);
}

// The bytes this process has made the system write to storage so far, as the system accounts
// them. Bytes that only reached the file cache do not count.
static uint64_t process_stored_size() {
    struct rusage_info_v2 usage = {};
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V2, (rusage_info_t *)&usage) != 0) return 0;
    return usage.ri_diskio_byteswritten;
}

// Another thread that notes how much this process had stored at one moment of a save: when the path
// first led to something other than the old file, or, with a recovery directory, when the recovery
// file that the save had made there was gone again.
struct StorageSampler {
    String path;
    uint64_t old_inode;        // 0 when there is no old file
    uint8_t old_first_byte;
    String recovery_directory; // empty: the moment the path changes
    std::atomic<bool> is_running;
    std::atomic<bool> should_stop;
    std::atomic<bool> has_sampled;
    std::atomic<uint64_t> stored_size;
};

static bool storage_sampler_is_at_moment(StorageSampler *sampler, char *content_path, uint64_t content_path_capacity) {
    if (sampler->recovery_directory.size == 0) {
        int32_t descriptor = open(test_c_string(sampler->path), O_RDONLY);
        if (descriptor < 0) return false;
        struct stat status;
        uint8_t first_byte = 0;
        bool is_changed = fstat(descriptor, &status) == 0 && status.st_ino != sampler->old_inode;
        is_changed = is_changed || (pread(descriptor, &first_byte, 1, 0) == 1 && first_byte != sampler->old_first_byte);
        close(descriptor);
        return is_changed;
    }
    struct stat status;
    if (content_path[0] != 0) return lstat(content_path, &status) != 0 && errno == ENOENT;
    DIR *directory = opendir(test_c_string(sampler->recovery_directory));
    if (directory == nullptr) return false;
    for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        uint64_t name_size = strlen(entry->d_name);
        if (name_size < 8 || strcmp(entry->d_name + name_size - 8, ".content") != 0) continue;
        snprintf(content_path, content_path_capacity, "%s/%s", test_c_string(sampler->recovery_directory), entry->d_name);
    }
    closedir(directory);
    return false;
}

// The entry point the OS demands for a thread.
static void *storage_sampler_run(void *argument) {
    StorageSampler *sampler = (StorageSampler *)argument;
    char content_path[PATH_MAX] = {};
    sampler->is_running.store(true);
    while (!sampler->should_stop.load()) {
        if (!storage_sampler_is_at_moment(sampler, content_path, sizeof(content_path))) continue;
        sampler->stored_size.store(process_stored_size());
        sampler->has_sampled.store(true);
        break;
    }
    return nullptr;
}

// No test can cut the power, so the system is asked instead how many bytes it had sent to storage
// for this process at the moments that count: a new file never takes the place of the old one, and
// no byte of a file is overwritten in place, before the complete new content was forced to storage;
// and the recovery file of an in-place rewrite is not removed before the rewritten file was forced
// there too. (Closing a file sends its bytes on their way as well, so the question has to be asked
// while the save still runs.)
static void test_save_stores_before_it_replaces() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "document.txt");
    String link_path = test_path(&files, "second-name.txt");
    String probe_path = test_path(&files, "probe");
    String recovery_directory = test_user_path(&files, "state/recovery");
    uint64_t seed = 0x570BED;
    constexpr uint64_t TEXT_SIZE = 300000;
    String old_text = test_random_bytes(&files.arena, TEXT_SIZE + 1000, &seed);
    String new_text = test_random_bytes(&files.arena, TEXT_SIZE, &seed);
    ((uint8_t *)(uintptr_t)new_text.data)[0] = (uint8_t)(old_text.data[0] + 1);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);

    // Where the system does not account for the writes of this process (a volume that another
    // process serves, an account that is switched off), the question cannot be asked.
    int32_t probe_descriptor = open(test_c_string(probe_path), O_WRONLY | O_CREAT | O_EXCL, 0600);
    uint64_t stored_size_before = process_stored_size();
    bool is_written = probe_descriptor >= 0 && pwrite(probe_descriptor, new_text.data, new_text.size, 0) == (ssize_t)new_text.size;
    uint64_t written_stored_size = process_stored_size() - stored_size_before;
    bool is_synced = is_written && fcntl(probe_descriptor, F_FULLFSYNC) == 0;
    uint64_t synced_stored_size = process_stored_size() - stored_size_before;
    close(probe_descriptor);
    unlink(test_c_string(probe_path));
    if (!is_synced || written_stored_size >= TEXT_SIZE || synced_stored_size < TEXT_SIZE) {
        printf("test_save_stores_before_it_replaces: the system does not tell here what went to storage, not tested\n");
        test_files_end(&files);
        return;
    }

    // 0: a new file, 1: a replacement, 2: an in-place rewrite, 3: file_write_all over a file,
    // 4: an in-place rewrite again, asked when its recovery file is gone.
    for (uint32_t kind = 0; kind < 5; kind += 1) {
        bool is_in_place = kind == 2 || kind == 4;
        uint64_t expected_stored_size = kind == 4 ? 2 * TEXT_SIZE : TEXT_SIZE;
        bool has_sampled = false;
        for (uint32_t run_index = 0; run_index < 20 && !has_sampled; run_index += 1) {
            unlink(test_c_string(path));
            unlink(test_c_string(link_path));
            if (kind != 0) CHECK(test_file_write(path, old_text));
            if (is_in_place) CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
            FileIdentity old_identity = test_identity(path);
            FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
            request.should_rewrite_in_place = is_in_place;

            StorageSampler sampler = {};
            sampler.path = path;
            sampler.old_inode = old_identity.inode;
            sampler.old_first_byte = kind == 0 ? new_text.data[0] : old_text.data[0];
            if (kind == 4) sampler.recovery_directory = recovery_directory;
            pthread_t thread;
            int32_t thread_result = pthread_create(&thread, nullptr, storage_sampler_run, &sampler);
            ASSERT(thread_result == 0);
            while (!sampler.is_running.load()) {
            }
            stored_size_before = process_stored_size();
            FileSaveOutcome outcome = {};
            FileResult result = kind == 3 ? file_write_all(path, new_text) : file_save(&request, &outcome, nullptr);
            // Only a sample from before the save returned was taken before the save closed its files.
            has_sampled = sampler.has_sampled.load();
            sampler.should_stop.store(true);
            pthread_join(thread, nullptr);
            CHECK(result == FileResult::Ok && test_file_equals(path, new_text));
            if (!has_sampled) continue;
            uint64_t stored_size = sampler.stored_size.load() - stored_size_before;
            CHECK(stored_size >= expected_stored_size);
            if (stored_size < expected_stored_size) {
                fprintf(stderr, "  kind %u: %llu bytes were stored at the moment\n", kind, (unsigned long long)stored_size);
            }
        }
        CHECK(has_sampled);
    }
    test_files_end(&files);
}

int main() {
    test_save_keeps_attributes_of_protected_files();
    test_save_stores_before_it_replaces();
    test_save_cancelled_at_the_last_moment();
    test_in_place_rewrite_checks_again();
    test_save_failures_leak_nothing();
    test_load_leaks_nothing();
    test_load_private_copy_of_protected_files();
    test_path_resolve_spells_every_component();
    test_directory_list_limits();
    test_user_directory_overrides();
    test_save_identity_survives_rename();
    test_in_place_rewrite_counts_recovery_file();
    return test_finish("file_review");
}
