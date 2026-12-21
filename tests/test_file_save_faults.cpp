#include "file_test_helpers.h"

#include <libproc.h>
#include <sys/acl.h>
#include <sys/resource.h>
#include <sys/xattr.h>

// Saving when something is in the way: protected and unreadable files and directories, failing
// operations, a file that changes or a cancel request that comes while the save runs, and the order
// in which a save stores and replaces.

constexpr uint64_t TEST_ARENA_SIZE = 64ull << 20;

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

static uint32_t permission_bits(String path) {
    struct stat status;
    if (lstat(test_c_string(path), &status) != 0) return UINT32_MAX;
    return status.st_mode & 07777;
}

// A file with an extended attribute and an access control list that its owner may not read.
static void write_only_file_create(TestFiles *files, String path, String text, String attribute_value) {
    CHECK(test_file_write(path, text));
    CHECK(setxattr(test_c_string(path), "user.comment", attribute_value.data, attribute_value.size, 0, 0) == 0);
    test_command_run_with_path(files, "/bin/chmod +a 'everyone deny writeextattr'", path);
    CHECK(chmod(test_c_string(path), 0200) == 0);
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
    uint32_t descriptor_count = test_open_descriptor_count();
    CHECK(test_save_text(read_only_path, new_text, test_identity(read_only_path), true, &outcome) == FileResult::Ok);
    CHECK(test_open_descriptor_count() == descriptor_count);
    CHECK(test_file_equals(read_only_path, new_text));
    CHECK((test_identity(read_only_path).mode & 07777) == 0444);
    CHECK(attribute_equals(read_only_path, "user.comment", value));

    String listed_path = test_path(&files, "listed.txt");
    CHECK(test_file_write(listed_path, string_literal("old text\n")));
    CHECK(setxattr(test_c_string(listed_path), "user.comment", value.data, value.size, 0, 0) == 0);
    test_command_run_with_path(&files, "/bin/chmod +a 'everyone deny writeextattr'", listed_path);
    CHECK(test_save_text(listed_path, new_text, test_identity(listed_path), false, &outcome) == FileResult::Ok);
    CHECK(test_file_equals(listed_path, new_text));
    CHECK(attribute_equals(listed_path, "user.comment", value));
    acl_t list = acl_get_file(test_c_string(listed_path), ACL_TYPE_EXTENDED);
    CHECK(list != nullptr);
    if (list != nullptr) acl_free(list);

    CHECK(test_directory_entry_count(files.directory) == 2);
    test_files_end(&files);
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
    CHECK(test_save_text(path, new_text, old_identity, false, &outcome) == FileResult::Ok);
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
        FileResult result = test_save_text(path, new_text, old_identity, false, &outcome);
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
    CHECK(test_save_text(closed_path, new_text, old_identity, false, &outcome) == FileResult::AccessDenied);
    CHECK(permission_bits(closed_path) == 0000 && test_identity(closed_path).inode == old_identity.inode);
    CHECK(test_save_text(closed_path, new_text, old_identity, true, &outcome) == FileResult::Ok);
    CHECK(permission_bits(closed_path) == 0000);
    CHECK(chmod(test_c_string(closed_path), 0600) == 0);
    CHECK(test_file_equals(closed_path, new_text));
    CHECK(test_directory_entry_count(files.directory) == 1);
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
    uint32_t descriptor_count = test_open_descriptor_count();
    FileSaveOutcome outcome = {};

    CHECK(test_save_text(path, old_text, {}, false, &outcome) == FileResult::Ok);
    CHECK(test_file_equals(path, old_text));
    FileIdentity identity = test_identity(path);
    CHECK(test_identity_is_exactly(&outcome.identity, &identity));
    CHECK(test_save_text(path, new_text, identity, false, &outcome) == FileResult::Ok);
    CHECK(test_file_equals(path, new_text) && test_identity(path).inode != identity.inode);

    identity = test_identity(read_only_path);
    CHECK(test_save_text(read_only_path, new_text, identity, false, &outcome) == FileResult::AccessDenied);
    CHECK(test_save_text(read_only_path, new_text, identity, true, &outcome) == FileResult::Ok);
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

    CHECK(test_open_descriptor_count() == descriptor_count);
    CHECK(chmod(test_c_string(directory), 0700) == 0);
    CHECK(test_directory_entry_count(directory) == 4);
    test_files_end(&files);
}

// Every operation of a save fails in turn. Whatever the save returns, it has closed every descriptor
// it opened, and a file it made writable for an in-place rewrite has its own permission bits back.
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
                test_command_run_with_path(&files, "/bin/chmod +a 'everyone allow read'", path);
                old_mode = kind == 2 ? 0444 : 0640;
                CHECK(chmod(test_c_string(path), (mode_t)old_mode) == 0);
            }
            if (kind == 2) CHECK(link(test_c_string(path), test_c_string(link_path)) == 0);
            FileIdentity old_identity = test_identity(path);
            FileSaveRequest request = test_save_request(path, &snapshot, old_identity);
            request.should_rewrite_in_place = kind == 2;
            request.should_replace_read_only_file = kind == 2;
            String nested_path = test_path(&files, "made/on/the/way/settings.txt");

            uint32_t descriptor_count = test_open_descriptor_count();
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
            CHECK(test_open_descriptor_count() == descriptor_count);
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

    static const RewriteDisturbance KINDS[] = {RewriteDisturbance::Append, RewriteDisturbance::Replace,
                                               RewriteDisturbance::Remove};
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
            while (!disturber.is_running.load()) {}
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
                if (name_size < prefix_size + suffix_size ||
                    strncmp(entry->d_name, canceller->name_prefix, prefix_size) != 0)
                    continue;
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
    CHECK(mkdir(test_c_string(test_user_path(&files, "state")), 0700) == 0 &&
          mkdir(test_c_string(recovery_directory), 0700) == 0);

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
            while (!canceller.is_running.load()) {}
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
    bool is_written =
        probe_descriptor >= 0 && pwrite(probe_descriptor, new_text.data, new_text.size, 0) == (ssize_t)new_text.size;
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
            while (!sampler.is_running.load()) {}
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

int main() {
    test_save_keeps_attributes_of_protected_files();
    test_save_stores_before_it_replaces();
    test_save_cancelled_at_the_last_moment();
    test_in_place_rewrite_checks_again();
    test_save_failures_leak_nothing();
    test_save_identity_survives_rename();
    test_in_place_rewrite_counts_recovery_file();
    test_save_keeps_metadata_of_unreadable_file();
    test_save_in_unreadable_directory();
    test_directory_sync_may_be_unsupported();
    return test_finish("file_save_faults");
}
