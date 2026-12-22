#include <sys/resource.h>

#include "file_test_helpers.h"

constexpr uint64_t TEST_ARENA_SIZE = 16ull << 20;

// The process can open nothing more, as when the watches of many projects hold every file
// descriptor it is allowed: whatever needs one says TooManyOpenFiles, which the application turns
// into words the user can act on, and nothing on disk changes. With descriptors again, all of it works.
static void test_no_file_descriptor_is_left() {
    TestFiles files;
    test_files_begin(&files, TEST_ARENA_SIZE);
    String old_text = string_literal("old text\n");
    String new_text = string_literal("new text\n");
    String path = test_path(&files, "file.txt");
    String linked_path = test_path(&files, "linked.txt");
    String second_name = test_path(&files, "second name.txt");
    String small_path = test_path(&files, "small");
    String new_path = test_path(&files, "new.txt");
    CHECK(test_file_write(path, old_text) && test_file_write(linked_path, old_text) &&
          test_file_write(small_path, old_text));
    CHECK(link(test_c_string(linked_path), test_c_string(second_name)) == 0);
    FileIdentity identity = test_identity(path);
    FileIdentity linked_identity = test_identity(linked_path);
    String state_directory = {};
    CHECK(user_directory_path(UserDirectory::State, &files.arena, &state_directory) == FileResult::Ok);
    String recovery_directory = path_join(state_directory, string_literal("recovery"), &files.arena);

    struct rlimit old_limit;
    CHECK(getrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    struct rlimit no_limit = old_limit;
    no_limit.rlim_cur = 0;
    CHECK(setrlimit(RLIMIT_NOFILE, &no_limit) == 0);

    FileSaveOutcome outcome = {};
    CHECK(test_save_text(path, new_text, identity, false, &outcome) == FileResult::TooManyOpenFiles);
    CHECK(test_save_text(new_path, new_text, {}, false, &outcome) == FileResult::TooManyOpenFiles);
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(new_text, &piece);
    FileSaveRequest rewrite = test_save_request(linked_path, &snapshot, linked_identity);
    rewrite.should_rewrite_in_place = true;
    CHECK(file_save(&rewrite, &outcome, nullptr) == FileResult::TooManyOpenFiles);
    FileContent content = {};
    CHECK(file_load(path, FILE_MEMORY_LOAD_SIZE_LIMIT, &content, nullptr) == FileResult::TooManyOpenFiles);
    CHECK(content.memory == nullptr);
    String read = {};
    CHECK(file_read_all(small_path, 1024, &files.arena, &read) == FileResult::TooManyOpenFiles);
    CHECK(file_write_all(small_path, new_text) == FileResult::TooManyOpenFiles);
    DirectoryEntry *entries = nullptr;
    uint32_t entry_count = 0;
    bool is_truncated = false;
    CHECK(directory_list(files.directory, 16, &files.arena, &entries, &entry_count, &is_truncated) ==
          FileResult::TooManyOpenFiles);
    FileRecovery *recoveries = nullptr;
    uint32_t recovery_count = 0;
    FileResult list_result = file_recovery_list(4, &files.arena, &recoveries, &recovery_count);
    CHECK(list_result == FileResult::TooManyOpenFiles || (list_result == FileResult::Ok && recovery_count == 0));
    // What needs no descriptor still works.
    FileIdentity identity_now = {};
    CHECK(file_identity_read(path, &identity_now) == FileResult::Ok && file_identity_equals(&identity_now, &identity));

    CHECK(setrlimit(RLIMIT_NOFILE, &old_limit) == 0);
    CHECK(test_file_equals(path, old_text) && test_file_equals(linked_path, old_text) &&
          test_file_equals(small_path, old_text));
    identity_now = test_identity(path);
    CHECK(file_identity_equals(&identity, &identity_now));
    struct stat status;
    CHECK(lstat(test_c_string(new_path), &status) != 0 && stat(test_c_string(second_name), &status) == 0 &&
          status.st_nlink == 2);
    CHECK(test_directory_entry_count(files.directory) == 4);
    // Nothing of the rewrite is left to be offered at the next start.
    CHECK(lstat(test_c_string(recovery_directory), &status) != 0 || test_directory_entry_count(recovery_directory) == 0);

    CHECK(test_save_text(path, new_text, identity, false, &outcome) == FileResult::Ok && test_file_equals(path, new_text));
    CHECK(file_save(&rewrite, &outcome, nullptr) == FileResult::Ok && test_file_equals(second_name, new_text));
    CHECK(file_load(path, FILE_MEMORY_LOAD_SIZE_LIMIT, &content, nullptr) == FileResult::Ok);
    CHECK(string_equals(content.text.bytes, new_text));
    file_content_destroy(&content);
    test_files_end(&files);
}

int main() {
    test_no_file_descriptor_is_left();
    return test_finish("file_descriptors");
}
