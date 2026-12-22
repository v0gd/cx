#include "file_test_helpers.h"

#include <sys/resource.h>

// Recovery files of unsaved documents in the file module: what is written is what is listed and
// loaded, an owner that holds its lock keeps what is its own, a kill at any step of a write leaves
// the earlier file or the new one whole, and nothing that only looks like a recovery file is
// offered, followed or removed.

constexpr uint64_t TEST_ARENA_SIZE = 256ull << 20;
constexpr uint64_t TEST_RECOVERY_ID = 0x1122334455667788ull;
// More than a write moves in one transfer.
constexpr uint64_t TEST_TRANSFER_SIZE = 1ull << 20;

static String recovery_directory(TestFiles *files) {
    return path_join(test_user_path(files, "state"), string_literal("recovery"), &files->arena);
}

static String recovery_name(TestFiles *files, const FileRecoveryOwner *owner, uint64_t id, const char *suffix) {
    StringBuilder name = string_builder_create(64, &files->arena);
    string_builder_append_hexadecimal(&name, owner->id, 16);
    string_builder_append_byte(&name, '-');
    string_builder_append_hexadecimal(&name, id, 16);
    string_builder_append(&name, string_from_c_string(suffix));
    return path_join(recovery_directory(files), string_builder_string(&name), &files->arena);
}

static FileResult recovery_write(const FileRecoveryOwner *owner, uint64_t id, String path, FileIdentity identity,
                                 String text) {
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(text, &piece);
    FileDocumentRecoveryRequest request = {};
    request.owner = owner;
    request.id = id;
    request.path = path;
    request.expected_identity = identity;
    request.snapshot = &snapshot;
    return file_document_recovery_write(&request, nullptr);
}

static FileResult recovery_remove(const FileRecoveryOwner *owner, uint64_t id) {
    return file_document_recovery_remove(owner, &id, 1);
}

// Lists as an editor that starts and ends at once: what it listed is its own for the call and
// left behind again, under its names, when the call returns.
static FileDocumentRecoveryList recovery_list(TestFiles *files, uint32_t limit) {
    FileDocumentRecoveryList list = {};
    FileRecoveryOwner lister = {};
    CHECK(file_document_recovery_list(&lister, limit, &files->arena, &list, nullptr) == FileResult::Ok);
    CHECK((lister.id != 0) == (list.recovery_count > 0));
    file_recovery_owner_close(&lister);
    return list;
}

static bool recovery_holds(const FileDocumentRecovery *recovery, String text) {
    FileContent content = {};
    if (file_document_recovery_load(recovery, &content, nullptr) != FileResult::Ok) return false;
    bool is_equal = string_equals(content.text.bytes, text) && !content.identity.is_present;
    file_content_destroy(&content);
    return is_equal;
}

static void test_written_text_is_listed_and_loaded() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "notes.txt");
    CHECK(test_file_write(path, string_literal("saved\n")));
    FileIdentity identity = test_identity(path);
    uint64_t seed = 7;
    String text = test_random_bytes(&files.arena, 3 * FILE_MEMORY_LOAD_SIZE_LIMIT / 64 + 17, &seed);

    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok && owner.id != 0);
    uint32_t descriptor_count = test_open_descriptor_count();
    CHECK(recovery_write(&owner, TEST_RECOVERY_ID, path, identity, text) == FileResult::Ok);
    CHECK(recovery_write(&owner, TEST_RECOVERY_ID + 1, {}, {}, string_literal("")) == FileResult::Ok);
    CHECK(test_open_descriptor_count() == descriptor_count);
    struct stat status;
    String recovery_path = recovery_name(&files, &owner, TEST_RECOVERY_ID, ".unsaved");
    CHECK(lstat(test_c_string(recovery_path), &status) == 0 && (status.st_mode & 07777) == 0600);
    CHECK(lstat(test_c_string(recovery_directory(&files)), &status) == 0 && (status.st_mode & 07777) == 0700);
    // The lock file and the two recovery files.
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 3);

    // The owner runs: nothing of it is listed, by however many who ask.
    FileDocumentRecoveryList list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 0 && !list.has_more && list.set_aside_count == 0);
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 3);

    // A later state takes the place of the earlier one.
    String later_text = string_literal("later text\n");
    CHECK(recovery_write(&owner, TEST_RECOVERY_ID, path, identity, later_text) == FileResult::Ok);
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 3);

    file_recovery_owner_abandon(&owner);
    CHECK(owner.id == 0);
    list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 2 && !list.has_more);
    uint32_t found_count = 0;
    for (uint32_t index = 0; index < list.recovery_count; index += 1) {
        const FileDocumentRecovery *recovery = &list.recoveries[index];
        if (recovery->path.size == 0) {
            CHECK(recovery->size == 0 && !recovery->expected_identity.is_present && recovery_holds(recovery, {}));
        } else {
            CHECK(string_equals(recovery->path, path) && recovery->size == later_text.size);
            CHECK(test_identity_is_exactly(&recovery->expected_identity, &identity));
            CHECK(recovery->written_seconds > 1700000000 && recovery_holds(recovery, later_text));
            found_count += 1;
        }
    }
    CHECK(found_count == 1);
    // The lock file of the dead owner went; the recovery files stay until somebody decides.
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 2);
    list = recovery_list(&files, 1);
    CHECK(list.recovery_count == 1 && list.has_more);

    list = recovery_list(&files, 16);
    for (uint32_t index = 0; index < list.recovery_count; index += 1) {
        CHECK(file_document_recovery_discard(&list.recoveries[index]) == FileResult::Ok);
        CHECK(file_document_recovery_discard(&list.recoveries[index]) == FileResult::Ok);
        FileContent content = {};
        CHECK(file_document_recovery_load(&list.recoveries[index], &content, nullptr) == FileResult::NotFound);
    }
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 0);
    CHECK(test_file_equals(path, string_literal("saved\n")));
    test_files_end(&files);
}

static void test_owner_keeps_its_files_and_removes_them() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    FileRecoveryOwner first = {};
    FileRecoveryOwner second = {};
    CHECK(file_recovery_owner_open(&first) == FileResult::Ok);
    CHECK(file_recovery_owner_open(&second) == FileResult::Ok && second.id != first.id);
    CHECK(recovery_write(&first, 1, {}, {}, string_literal("first\n")) == FileResult::Ok);
    CHECK(recovery_write(&second, 1, {}, {}, string_literal("second\n")) == FileResult::Ok);
    // What a write of the running owner has not finished is its own too.
    String partial_path = recovery_name(&files, &first, 2, ".unsaved.partial");
    CHECK(test_file_write(partial_path, string_literal("half")));

    file_recovery_owner_abandon(&second);
    FileDocumentRecoveryList list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 1 && recovery_holds(&list.recoveries[0], string_literal("second\n")));
    CHECK(test_path_exists(partial_path) && test_path_exists(recovery_name(&files, &first, 1, ".unsaved")));

    // An owner removes only what is its own, and an owner that ends in order leaves no lock file.
    CHECK(recovery_remove(&first, 1) == FileResult::Ok);
    CHECK(recovery_remove(&first, 1) == FileResult::Ok);
    CHECK(recovery_remove(&first, 2) == FileResult::Ok && !test_path_exists(partial_path));
    file_recovery_owner_close(&first);
    file_recovery_owner_close(&first);
    CHECK(first.id == 0 && test_directory_entry_count(recovery_directory(&files)) == 1);
    list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 1);

    // Without an owner nothing is written.
    FileRecoveryOwner none = {};
    CHECK(recovery_write(&none, 1, {}, {}, string_literal("x")) == FileResult::SystemError);
    CHECK(recovery_remove(&none, 1) == FileResult::Ok);
    file_recovery_owner_abandon(&none);
    test_files_end(&files);
}

// A write that is killed or fails at any of its operations leaves the earlier recovery file or
// the new one, whole, and nothing half-written is ever listed.
static void test_write_survives_a_fault_at_every_step() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    uint64_t seed = 11;
    String old_text = test_random_bytes(&files.arena, 2 * TEST_TRANSFER_SIZE + 5, &seed);
    String new_text = test_random_bytes(&files.arena, 3 * TEST_TRANSFER_SIZE + 9, &seed);
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    CHECK(recovery_write(&owner, TEST_RECOVERY_ID, {}, {}, old_text) == FileResult::Ok);
    uint64_t operation_count = file_fault_operation_count.load();
    CHECK(operation_count >= 10);
    CHECK(recovery_write(&owner, TEST_RECOVERY_ID, {}, {}, new_text) == FileResult::Ok);
    operation_count = file_fault_operation_count.load();
    CHECK(recovery_remove(&owner, TEST_RECOVERY_ID) == FileResult::Ok);
    file_recovery_owner_close(&owner);
    // The last owner takes the empty directory with it.
    CHECK(!test_path_exists(recovery_directory(&files)));

    uint32_t old_count = 0;
    uint32_t new_count = 0;
    for (uint32_t kind_index = 0; kind_index < 2; kind_index += 1) {
        FileFaultKind kind = kind_index == 0 ? FileFaultKind::Fail : FileFaultKind::Exit;
        for (uint64_t operation_index = 0; operation_index < operation_count; operation_index += 1) {
            uint64_t used_size = files.arena.used_size;
            CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
            CHECK(recovery_write(&owner, TEST_RECOVERY_ID, {}, {}, old_text) == FileResult::Ok);
            String partial_path = recovery_name(&files, &owner, TEST_RECOVERY_ID, ".unsaved.partial");
            bool is_new_expected = false;
            if (kind == FileFaultKind::Fail) {
                file_fault = {kind, operation_index};
                FileResult result = recovery_write(&owner, TEST_RECOVERY_ID, {}, {}, new_text);
                file_fault = {};
                is_new_expected = result == FileResult::Ok;
                // A write that failed removed what it had begun, unless removing is what failed.
                CHECK(result == FileResult::Ok || operation_index + 1 == operation_count || !test_path_exists(partial_path));
            } else {
                fflush(stdout);
                fflush(stderr);
                pid_t child = fork();
                ASSERT(child >= 0);
                if (child == 0) {
                    file_fault = {kind, operation_index};
                    _exit(100 + (int32_t)recovery_write(&owner, TEST_RECOVERY_ID, {}, {}, new_text));
                }
                CHECK(test_child_wait(child).is_killed);
            }
            file_recovery_owner_abandon(&owner);
            FileDocumentRecoveryList list = recovery_list(&files, 16);
            CHECK(list.recovery_count == 1 && list.set_aside_count == 0);
            CHECK(!test_path_exists(partial_path));
            if (list.recovery_count == 1) {
                bool is_old = recovery_holds(&list.recoveries[0], old_text);
                bool is_new = recovery_holds(&list.recoveries[0], new_text);
                CHECK(is_old || is_new);
                CHECK(kind == FileFaultKind::Exit || is_new == is_new_expected);
                old_count += is_old ? 1 : 0;
                new_count += is_new ? 1 : 0;
                CHECK(file_document_recovery_discard(&list.recoveries[0]) == FileResult::Ok);
            }
            CHECK(test_directory_entry_count(recovery_directory(&files)) == 0);
            arena_rewind(&files.arena, used_size);
        }
    }
    CHECK(old_count > 0 && new_count > 0);

    // The first write of a document, killed: there is nothing whole yet, and nothing is offered.
    for (uint64_t operation_index = 0; operation_index < operation_count; operation_index += 1) {
        CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
        fflush(stdout);
        fflush(stderr);
        pid_t child = fork();
        ASSERT(child >= 0);
        if (child == 0) {
            file_fault = {FileFaultKind::Exit, operation_index};
            _exit(100 + (int32_t)recovery_write(&owner, TEST_RECOVERY_ID, {}, {}, new_text));
        }
        CHECK(test_child_wait(child).is_killed);
        file_recovery_owner_abandon(&owner);
        uint64_t used_size = files.arena.used_size;
        FileDocumentRecoveryList list = recovery_list(&files, 16);
        CHECK(list.recovery_count <= 1 && list.set_aside_count == 0);
        if (list.recovery_count == 1) {
            CHECK(recovery_holds(&list.recoveries[0], new_text));
            CHECK(file_document_recovery_discard(&list.recoveries[0]) == FileResult::Ok);
        }
        CHECK(test_directory_entry_count(recovery_directory(&files)) == 0);
        arena_rewind(&files.arena, used_size);
    }
    test_files_end(&files);
}

static void test_cancelled_write_keeps_the_earlier_file() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    CHECK(recovery_write(&owner, 1, {}, {}, string_literal("earlier\n")) == FileResult::Ok);
    JobControl control = {};
    control.is_cancel_requested.store(true);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(string_literal("later\n"), &piece);
    FileDocumentRecoveryRequest request = {};
    request.owner = &owner;
    request.id = 1;
    request.snapshot = &snapshot;
    CHECK(file_document_recovery_write(&request, &control) == FileResult::Cancelled);
    CHECK(!test_path_exists(recovery_name(&files, &owner, 1, ".unsaved.partial")));

    // A text above the limit and a path above the limit are refused before anything is made.
    uint8_t *large = memory_reserve(FILE_DOCUMENT_RECOVERY_SIZE_LIMIT + 1);
    CHECK(recovery_write(&owner, 2, {}, {}, {large, FILE_DOCUMENT_RECOVERY_SIZE_LIMIT + 1}) == FileResult::TooLarge);
    CHECK(recovery_write(&owner, 2, {large, FILE_DOCUMENT_RECOVERY_PATH_SIZE_LIMIT + 1}, {}, string_literal("x")) ==
          FileResult::TooLarge);
    memory_release(large, FILE_DOCUMENT_RECOVERY_SIZE_LIMIT + 1);
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 2);

    file_recovery_owner_abandon(&owner);
    FileDocumentRecoveryList list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 1 && recovery_holds(&list.recoveries[0], string_literal("earlier\n")));
    test_files_end(&files);
}

// The bytes of a recovery file that a dead owner left, for a test to damage.
static String dead_recovery_bytes(TestFiles *files, String path, String text, String *recovery_path) {
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    CHECK(recovery_write(&owner, TEST_RECOVERY_ID, path, {}, text) == FileResult::Ok);
    *recovery_path = recovery_name(files, &owner, TEST_RECOVERY_ID, ".unsaved");
    file_recovery_owner_abandon(&owner);
    return test_file_bytes(files, *recovery_path);
}

static uint32_t unused_count(TestFiles *files) {
    String unused = path_join(recovery_directory(files), string_literal("unused"), &files->arena);
    uint32_t count = test_directory_entry_count(unused);
    return count == UINT32_MAX ? 0 : count;
}

static void unused_empty(TestFiles *files) {
    String unused = path_join(recovery_directory(files), string_literal("unused"), &files->arena);
    if (test_path_exists(unused)) test_directory_remove(unused);
}

// A recovery file that is cut at any length, or has any byte of its record or one of its content
// changed, is never listed and never loaded: it is set aside, and nothing is removed.
static void test_damaged_files_are_set_aside() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String text = string_literal("the text of the user\nin two lines\n");
    String recovery_path = {};
    String bytes = dead_recovery_bytes(&files, string_literal("/a/path/of the file.txt"), text, &recovery_path);
    CHECK(bytes.data != nullptr && bytes.size > text.size);
    uint64_t record_size = bytes.size - text.size;
    uint8_t *damaged = arena_allocate_array<uint8_t>(&files.arena, bytes.size);

    for (uint64_t size = 0; size < bytes.size; size += 1) {
        uint64_t used_size = files.arena.used_size;
        CHECK(test_file_write(recovery_path, {bytes.data, size}));
        FileDocumentRecoveryList list = recovery_list(&files, 16);
        CHECK(list.recovery_count == 0 && list.set_aside_count == 1 && list.set_aside_failure_count == 0);
        CHECK(!test_path_exists(recovery_path) && unused_count(&files) == 1);
        unused_empty(&files);
        arena_rewind(&files.arena, used_size);
    }
    for (uint64_t offset = 0; offset < bytes.size; offset += 1) {
        // Every byte of the record, and the content at a few places.
        if (offset >= record_size && offset % 7 != 0 && offset + 1 != bytes.size) continue;
        uint64_t used_size = files.arena.used_size;
        for (uint8_t mask = 1; mask != 0; mask = (uint8_t)(mask << 1)) {
            memcpy(damaged, bytes.data, bytes.size);
            damaged[offset] ^= mask;
            CHECK(test_file_write(recovery_path, {damaged, bytes.size}));
            FileDocumentRecoveryList list = recovery_list(&files, 16);
            CHECK(list.recovery_count == 0 && list.set_aside_count == 1);
            CHECK(!test_path_exists(recovery_path) && unused_count(&files) == 1);
            unused_empty(&files);
            arena_rewind(&files.arena, used_size);
        }
    }

    // Damage that comes between the listing and the loading is found by the loading.
    CHECK(test_file_write(recovery_path, bytes));
    FileDocumentRecoveryList list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 1 && string_equals(list.recoveries[0].path, string_literal("/a/path/of the file.txt")));
    // The listing made the file one of the lister, under another name.
    CHECK(!test_path_exists(recovery_path));
    recovery_path = list.recoveries[0].recovery_path;
    memcpy(damaged, bytes.data, bytes.size);
    damaged[bytes.size - 1] ^= 0x20;
    CHECK(test_file_write(recovery_path, {damaged, bytes.size}));
    FileContent content = {};
    CHECK(file_document_recovery_load(&list.recoveries[0], &content, nullptr) == FileResult::VerifyFailed);
    CHECK(content.memory == nullptr && !test_path_exists(recovery_path) && unused_count(&files) == 1);

    // With bytes behind its content, or more content than its record says, a file is none.
    unused_empty(&files);
    uint8_t *longer = arena_allocate_array<uint8_t>(&files.arena, bytes.size + 1);
    memcpy(longer, bytes.data, bytes.size);
    longer[bytes.size] = '\n';
    CHECK(test_file_write(recovery_path, {longer, bytes.size + 1}));
    list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 0 && list.set_aside_count == 1 &&
          string_ends_with(list.unused_directory, string_literal("/recovery/unused")));
    test_files_end(&files);
}

// What has the name of a recovery file and is something else is set aside by its name: a link is
// never followed and what it leads to never changed.
static void test_names_that_are_no_files_are_set_aside() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String user_file = test_path(&files, "precious.txt");
    String user_text = string_literal("the user's own file\n");
    CHECK(test_file_write(user_file, user_text));
    FileIdentity user_identity = test_identity(user_file);
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    String link_path = recovery_name(&files, &owner, 1, ".unsaved");
    String directory_path = recovery_name(&files, &owner, 2, ".unsaved");
    String pipe_path = recovery_name(&files, &owner, 3, ".unsaved");
    String partial_link_path = recovery_name(&files, &owner, 4, ".unsaved.partial");
    String hard_link_path = recovery_name(&files, &owner, 5, ".unsaved.partial");
    String dangling_path = recovery_name(&files, &owner, 6, ".unsaved");
    CHECK(symlink(test_c_string(user_file), test_c_string(link_path)) == 0);
    CHECK(mkdir(test_c_string(directory_path), 0700) == 0);
    CHECK(test_file_write(path_join(directory_path, string_literal("inside"), &files.arena), string_literal("kept")));
    CHECK(mkfifo(test_c_string(pipe_path), 0600) == 0);
    CHECK(symlink(test_c_string(user_file), test_c_string(partial_link_path)) == 0);
    CHECK(link(test_c_string(user_file), test_c_string(hard_link_path)) == 0);
    CHECK(symlink("nowhere", test_c_string(dangling_path)) == 0);

    // The running owner writes over none of them: a write makes its own partial file anew.
    CHECK(recovery_write(&owner, 4, {}, {}, string_literal("four\n")) == FileResult::Ok);
    CHECK(recovery_write(&owner, 5, {}, {}, string_literal("five\n")) == FileResult::Ok);
    CHECK(recovery_write(&owner, 1, {}, {}, string_literal("one\n")) == FileResult::Ok);
    CHECK(recovery_write(&owner, 2, {}, {}, string_literal("two\n")) != FileResult::Ok);
    CHECK(test_file_equals(user_file, user_text));
    FileIdentity identity_now = test_identity(user_file);
    CHECK(file_identity_equals(&identity_now, &user_identity));
    CHECK(recovery_remove(&owner, 1) == FileResult::Ok);
    CHECK(recovery_remove(&owner, 4) == FileResult::Ok);
    CHECK(recovery_remove(&owner, 5) == FileResult::Ok);
    CHECK(symlink(test_c_string(user_file), test_c_string(link_path)) == 0);

    file_recovery_owner_abandon(&owner);
    FileDocumentRecoveryList list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 0 && list.set_aside_count == 4 && list.set_aside_failure_count == 0);
    CHECK(unused_count(&files) == 4);
    CHECK(test_file_equals(user_file, user_text));
    identity_now = test_identity(user_file);
    CHECK(file_identity_equals(&identity_now, &user_identity));
    // Only the unused directory is left where the names were.
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 1);

    // A listed recovery file that is replaced by a link before it is loaded or discarded.
    String recovery_path = {};
    String bytes = dead_recovery_bytes(&files, {}, string_literal("text\n"), &recovery_path);
    CHECK(bytes.data != nullptr);
    list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 1);
    recovery_path = list.recoveries[0].recovery_path;
    CHECK(unlink(test_c_string(recovery_path)) == 0 && symlink(test_c_string(user_file), test_c_string(recovery_path)) == 0);
    FileContent content = {};
    CHECK(file_document_recovery_load(&list.recoveries[0], &content, nullptr) == FileResult::VerifyFailed);
    CHECK(symlink(test_c_string(user_file), test_c_string(recovery_path)) == 0);
    CHECK(file_document_recovery_discard(&list.recoveries[0]) == FileResult::Ok);
    CHECK(!test_path_exists(recovery_path) && test_file_equals(user_file, user_text));

    // A path that is not a recovery file of the recovery directory is neither loaded nor removed.
    FileDocumentRecovery foreign = {};
    foreign.recovery_path = user_file;
    CHECK(file_document_recovery_discard(&foreign) == FileResult::NotFound);
    CHECK(file_document_recovery_load(&foreign, &content, nullptr) == FileResult::NotFound);
    foreign.recovery_path = path_join(recovery_directory(&files), string_literal("../../precious.txt"), &files.arena);
    CHECK(file_document_recovery_discard(&foreign) == FileResult::NotFound);
    CHECK(test_file_equals(user_file, user_text));
    unused_empty(&files);
    test_files_end(&files);
}

static void test_hostile_recovery_directory_is_refused() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String state = test_user_path(&files, "state");
    String directory = recovery_directory(&files);
    String elsewhere = test_path(&files, "elsewhere");
    CHECK(mkdir(test_c_string(state), 0700) == 0 && mkdir(test_c_string(elsewhere), 0700) == 0);
    FileRecoveryOwner owner = {};
    FileRecoveryOwner lister = {};
    FileDocumentRecoveryList list = {};

    // A file where the directory belongs.
    CHECK(test_file_write(directory, string_literal("not a directory")));
    CHECK(file_recovery_owner_open(&owner) != FileResult::Ok && owner.id == 0);
    CHECK(file_document_recovery_list(&lister, 16, &files.arena, &list, nullptr) != FileResult::Ok);
    CHECK(test_file_equals(directory, string_literal("not a directory")));
    CHECK(unlink(test_c_string(directory)) == 0);

    // A link to a directory elsewhere: nothing is made in it.
    CHECK(symlink(test_c_string(elsewhere), test_c_string(directory)) == 0);
    CHECK(file_recovery_owner_open(&owner) != FileResult::Ok && owner.id == 0);
    CHECK(file_document_recovery_list(&lister, 16, &files.arena, &list, nullptr) != FileResult::Ok);
    CHECK(test_directory_entry_count(elsewhere) == 0);
    CHECK(unlink(test_c_string(directory)) == 0);

    // A directory that cannot be read or written.
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    CHECK(recovery_write(&owner, 1, {}, {}, string_literal("kept\n")) == FileResult::Ok);
    CHECK(chmod(test_c_string(directory), 0) == 0);
    CHECK(recovery_write(&owner, 1, {}, {}, string_literal("lost\n")) == FileResult::AccessDenied);
    CHECK(recovery_remove(&owner, 1) == FileResult::AccessDenied);
    CHECK(file_document_recovery_list(&lister, 16, &files.arena, &list, nullptr) == FileResult::AccessDenied);
    FileRecoveryOwner second = {};
    CHECK(file_recovery_owner_open(&second) == FileResult::AccessDenied);
    CHECK(chmod(test_c_string(directory), 0700) == 0);
    file_recovery_owner_abandon(&owner);
    list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 1 && recovery_holds(&list.recoveries[0], string_literal("kept\n")));

    // No descriptor left: nothing is written and what is there stays.
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    struct rlimit old_limit;
    CHECK(getrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    struct rlimit no_limit = old_limit;
    no_limit.rlim_cur = 0;
    CHECK(setrlimit(RLIMIT_NOFILE, &no_limit) == 0);
    FileResult write_result = recovery_write(&owner, 2, {}, {}, string_literal("two\n"));
    FileResult open_result = file_recovery_owner_open(&second);
    FileResult list_result = file_document_recovery_list(&lister, 16, &files.arena, &list, nullptr);
    FileContent content = {};
    FileDocumentRecoveryList listed_before = {};
    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    CHECK(write_result == FileResult::TooManyOpenFiles && open_result == FileResult::TooManyOpenFiles &&
          list_result == FileResult::TooManyOpenFiles);
    file_recovery_owner_abandon(&owner);
    listed_before = recovery_list(&files, 16);
    CHECK(listed_before.recovery_count == 1);
    CHECK(setrlimit(RLIMIT_NOFILE, &no_limit) == 0);
    FileResult load_result = file_document_recovery_load(&listed_before.recoveries[0], &content, nullptr);
    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    CHECK(load_result == FileResult::TooManyOpenFiles && content.memory == nullptr);
    CHECK(recovery_holds(&listed_before.recoveries[0], string_literal("kept\n")));
    test_files_end(&files);
}

// The unused directory keeps the newest files that were set aside, within its limits.
static void test_unused_directory_stays_within_its_limits() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    uint32_t file_count = FILE_RECOVERY_UNUSED_COUNT_LIMIT + 5;
    for (uint32_t index = 0; index < file_count; index += 1) {
        CHECK(test_file_write(recovery_name(&files, &owner, index, ".unsaved"), string_literal("no record")));
    }
    file_recovery_owner_abandon(&owner);
    FileDocumentRecoveryList list = recovery_list(&files, 4);
    CHECK(list.recovery_count == 0 && list.set_aside_count == file_count && !list.has_more);
    CHECK(unused_count(&files) == FILE_RECOVERY_UNUSED_COUNT_LIMIT);
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 1);

    // One that is larger than the limit of bytes stays alone, as the newest.
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    String large_path = recovery_name(&files, &owner, 1, ".unsaved");
    int32_t descriptor = open(test_c_string(large_path), O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(descriptor >= 0 && ftruncate(descriptor, (off_t)FILE_RECOVERY_UNUSED_SIZE_LIMIT + 1) == 0);
    close(descriptor);
    file_recovery_owner_abandon(&owner);
    list = recovery_list(&files, 4);
    CHECK(list.set_aside_count == 1 && unused_count(&files) == 1);
    test_files_end(&files);
}

// The content file of a rewrite that died before the record of its path was made holds text of
// the user: it is set aside, not removed.
static void test_rewrite_content_without_path_is_set_aside() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String directory = recovery_directory(&files);
    CHECK(mkdir(test_c_string(test_user_path(&files, "state")), 0700) == 0 && mkdir(test_c_string(directory), 0700) == 0);
    String orphan_path = path_join(directory, string_literal("00000000000000AA.content"), &files.arena);
    String partial_path = path_join(directory, string_literal("00000000000000AA.path.partial"), &files.arena);
    String kept_content = path_join(directory, string_literal("00000000000000BB.content"), &files.arena);
    String kept_path = path_join(directory, string_literal("00000000000000BB.path"), &files.arena);
    String held_path = path_join(directory, string_literal("00000000000000CC.content"), &files.arena);
    CHECK(test_file_write(orphan_path, string_literal("text of the user")) &&
          test_file_write(partial_path, string_literal("/a")));
    CHECK(test_file_write(kept_content, string_literal("complete")) &&
          test_file_write(kept_path, string_literal("/a/file")));
    CHECK(test_file_write(held_path, string_literal("being written")));
    int32_t held_descriptor = open(test_c_string(held_path), O_RDWR | O_EXLOCK);
    CHECK(held_descriptor >= 0);

    FileRecovery *rewrites = nullptr;
    uint32_t rewrite_count = 0;
    CHECK(file_recovery_list(16, &files.arena, &rewrites, &rewrite_count) == FileResult::Ok && rewrite_count == 1);
    CHECK(test_path_exists(orphan_path));
    FileDocumentRecoveryList list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 0 && list.set_aside_count == 1 && unused_count(&files) == 1);
    CHECK(!test_path_exists(orphan_path) && !test_path_exists(partial_path));
    CHECK(test_path_exists(kept_content) && test_path_exists(kept_path) && test_path_exists(held_path));
    String name = {};
    String unused = path_join(directory, string_literal("unused"), &files.arena);
    CHECK(test_directory_find(&files, unused, "", &name) >= 1);
    close(held_descriptor);
    CHECK(file_recovery_list(16, &files.arena, &rewrites, &rewrite_count) == FileResult::Ok && rewrite_count == 1);
    test_files_end(&files);
}

// A directory with far more entries than a listing reads costs a start a bounded number of them.
static void test_large_directory_is_read_up_to_the_limit() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    CHECK(recovery_write(&owner, 1, {}, {}, string_literal("text\n")) == FileResult::Ok);
    file_recovery_owner_abandon(&owner);
    String directory = recovery_directory(&files);
    char name[64];
    uint32_t junk_count = FILE_RECOVERY_DIRECTORY_ENTRY_LIMIT + 200;
    for (uint32_t index = 0; index < junk_count; index += 1) {
        snprintf(name, sizeof(name), "junk-%u", index);
        int32_t descriptor = open(test_c_string(path_join(directory, string_from_c_string(name), &files.arena)),
                                  O_WRONLY | O_CREAT | O_EXCL, 0600);
        CHECK(descriptor >= 0);
        close(descriptor);
    }
    uint64_t start = test_thread_time_nanoseconds();
    FileDocumentRecoveryList list = recovery_list(&files, 16);
    uint64_t used = test_thread_time_nanoseconds() - start;
    CHECK(list.has_more && list.recovery_count <= 1);
    printf("listing a recovery directory of %u entries: %.2f ms of this thread\n", junk_count + 1, (double)used / 1.0e6);
    CHECK(used < 500000000);
    // Nothing that has another name was touched.
    CHECK(test_directory_entry_count(directory) >= junk_count);
    test_files_end(&files);
}

// What the listing does with what it lists: the file becomes one of the lister, of two listers
// one gets it, text that the file of the document holds already is not offered, and a listing
// reads a bounded number of bytes.
static void test_listed_files_belong_to_the_lister() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String path = test_path(&files, "notes.txt");
    String other_path = test_path(&files, "other.txt");
    CHECK(test_file_write(path, string_literal("saved\n")) && test_file_write(other_path, string_literal("other\n")));
    // A start that finds nothing takes no lock and makes nothing.
    FileRecoveryOwner nobody = {};
    FileDocumentRecoveryList nothing = {};
    CHECK(file_document_recovery_list(&nobody, 16, &files.arena, &nothing, nullptr) == FileResult::Ok);
    CHECK(nobody.id == 0 && nothing.recovery_count == 0 && !test_path_exists(recovery_directory(&files)));
    FileRecoveryOwner dead = {};
    CHECK(file_recovery_owner_open(&dead) == FileResult::Ok);
    CHECK(recovery_write(&dead, 1, path, test_identity(path), string_literal("unsaved\n")) == FileResult::Ok);
    CHECK(recovery_write(&dead, 2, {}, {}, string_literal("without a file\n")) == FileResult::Ok);
    // The text of this one is what its file holds: the save happened, the removal did not.
    CHECK(recovery_write(&dead, 3, other_path, {}, string_literal("other\n")) == FileResult::Ok);
    // Same size, other bytes.
    CHECK(recovery_write(&dead, 4, other_path, {}, string_literal("OTHER\n")) == FileResult::Ok);
    uint64_t dead_id = dead.id;
    file_recovery_owner_abandon(&dead);

    FileRecoveryOwner first = {};
    FileRecoveryOwner second = {};
    FileDocumentRecoveryList first_list = {};
    FileDocumentRecoveryList second_list = {};
    CHECK(file_document_recovery_list(&first, 16, &files.arena, &first_list, nullptr) == FileResult::Ok);
    CHECK(first.id != 0 && first.id != dead_id && first_list.recovery_count == 3 && first_list.saved_count == 1);
    CHECK(test_file_equals(other_path, string_literal("other\n")));
    // While the first runs, a second editor is offered nothing, and removes nothing.
    CHECK(file_document_recovery_list(&second, 16, &files.arena, &second_list, nullptr) == FileResult::Ok);
    CHECK(second.id == 0 && second_list.recovery_count == 0 && second_list.set_aside_count == 0);
    // The lock file of the first and its three files.
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 4);
    for (uint32_t index = 0; index < first_list.recovery_count; index += 1) {
        const FileDocumentRecovery *recovery = &first_list.recoveries[index];
        CHECK(recovery->id != 0 && test_path_exists(recovery->recovery_path));
        CHECK(string_equals(recovery->recovery_path, recovery_name(&files, &first, recovery->id, ".unsaved")));
        CHECK(recovery->age_seconds < 3600);
    }

    // The first writes a later state of one, as it does for a document that was restored from it,
    // removes another, and dies: the next start is offered the two that are left, the later text.
    uint64_t kept_id = 0;
    uint64_t removed_id = 0;
    for (uint32_t index = 0; index < first_list.recovery_count; index += 1) {
        if (string_equals(first_list.recoveries[index].path, path)) kept_id = first_list.recoveries[index].id;
        if (string_equals(first_list.recoveries[index].path, other_path)) removed_id = first_list.recoveries[index].id;
    }
    CHECK(recovery_write(&first, kept_id, path, test_identity(path), string_literal("unsaved and more\n")) ==
          FileResult::Ok);
    file_document_recovery_remove_name(&first, removed_id);
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 3);
    file_recovery_owner_abandon(&first);
    CHECK(file_document_recovery_list(&second, 16, &files.arena, &second_list, nullptr) == FileResult::Ok);
    CHECK(second.id != 0 && second_list.recovery_count == 2);
    for (uint32_t index = 0; index < second_list.recovery_count; index += 1) {
        const FileDocumentRecovery *recovery = &second_list.recoveries[index];
        CHECK(recovery_holds(recovery, recovery->path.size > 0 ? string_literal("unsaved and more\n")
                                                               : string_literal("without a file\n")));
    }
    // An owner that ends in order leaves what it did not remove to the next start.
    file_recovery_owner_close(&second);
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 2);
    CHECK(recovery_list(&files, 16).recovery_count == 2);
    test_files_end(&files);
}

// The volume of the state directory is full: the write is refused with the reason, the recovery
// file of before stays whole, nothing half is left, and with room the next write succeeds. Needs
// a small volume, so it runs only with CX_TEST_DISK_IMAGES.
static void test_full_volume_keeps_the_earlier_file() {
    if (!test_disk_images_are_requested()) return;
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    TestVolume volume;
    bool is_attached = test_volume_attach(&files, "HFS+", 100, &volume);
    CHECK(is_attached);
    if (!is_attached) {
        test_files_end(&files);
        return;
    }
    String state_directory = test_user_path(&files, "state");
    String volume_state_directory = path_join(volume.path, string_literal("state"), &files.arena);
    rmdir(test_c_string(state_directory));
    CHECK(mkdir(test_c_string(volume_state_directory), 0700) == 0);
    CHECK(symlink(test_c_string(volume_state_directory), test_c_string(state_directory)) == 0);

    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    CHECK(recovery_write(&owner, 1, {}, {}, string_literal("the earlier text\n")) == FileResult::Ok);

    String filler_path = path_join(volume.path, string_literal("filler"), &files.arena);
    int32_t descriptor = open(test_c_string(filler_path), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(descriptor >= 0);
    static uint8_t zeros[1 << 16];
    for (uint64_t size = sizeof(zeros); size > 0; size /= 2) {
        while (write(descriptor, zeros, size) == (int64_t)size) {}
    }
    CHECK(fcntl(descriptor, F_FULLFSYNC) == 0 && close(descriptor) == 0);
    CHECK(test_volume_free_size(volume.path) == 0);

    uint64_t large_size = 4ull << 20;
    uint8_t *large = arena_allocate_array<uint8_t>(&files.arena, large_size);
    memset(large, 'l', large_size);
    CHECK(recovery_write(&owner, 1, {}, {}, {large, large_size}) == FileResult::NoSpace);
    CHECK(recovery_write(&owner, 2, {}, {}, {large, large_size}) == FileResult::NoSpace);
    // The lock file and the one recovery file.
    CHECK(test_directory_entry_count(recovery_directory(&files)) == 2);
    String earlier = test_file_bytes(&files, recovery_name(&files, &owner, 1, ".unsaved"));
    CHECK(string_ends_with(earlier, string_literal("the earlier text\n")));
    // Another editor that starts on the full volume is told, and takes nothing away.
    FileRecoveryOwner other = {};
    FileResult other_result = file_recovery_owner_open(&other);
    CHECK(other_result == FileResult::Ok || other_result == FileResult::NoSpace);
    file_recovery_owner_close(&other);
    CHECK(test_path_exists(recovery_name(&files, &owner, 1, ".unsaved")));

    CHECK(unlink(test_c_string(filler_path)) == 0);
    CHECK(recovery_write(&owner, 1, {}, {}, {large, large_size}) == FileResult::Ok);
    file_recovery_owner_abandon(&owner);
    FileDocumentRecoveryList list = recovery_list(&files, 16);
    CHECK(list.recovery_count == 1 && list.recoveries[0].size == large_size);
    CHECK(recovery_holds(&list.recoveries[0], {large, large_size}));

    CHECK(unlink(test_c_string(state_directory)) == 0);
    CHECK(test_volume_detach(&files, &volume));
    test_files_end(&files);
}

int main() {
    test_written_text_is_listed_and_loaded();
    test_owner_keeps_its_files_and_removes_them();
    test_write_survives_a_fault_at_every_step();
    test_cancelled_write_keeps_the_earlier_file();
    test_damaged_files_are_set_aside();
    test_names_that_are_no_files_are_set_aside();
    test_hostile_recovery_directory_is_refused();
    test_unused_directory_stays_within_its_limits();
    test_rewrite_content_without_path_is_set_aside();
    test_large_directory_is_read_up_to_the_limit();
    test_listed_files_belong_to_the_lister();
    test_full_volume_keeps_the_earlier_file();
    return test_finish("file_document_recovery");
}
