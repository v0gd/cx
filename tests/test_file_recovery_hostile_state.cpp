#include "file/file_internal.h"
#include "file_test_helpers.h"

// A recovery directory that somebody else filled: records that are made up, with hashes that
// hold; ten thousand entries; names that lead elsewhere. What a start does with it removes
// nothing of the user that the editor cannot prove to be its own, offers only what is whole,
// never waits, and stays within the bounds file.h states. The records are written here by the
// formats file/file_document_recovery.cpp states, not by the code under test.

constexpr uint64_t TEST_ARENA_SIZE = 512ull << 20;
constexpr uint64_t DEAD_OWNER_ID = 0x1111222233334444ull;
// What one start of the application asks about (SESSION_DOCUMENT_RECOVERY_LIMIT).
constexpr uint32_t START_RECOVERY_LIMIT = 16;

static TestFiles files;
static String directory;

static String recovery_directory() {
    return test_user_path(&files, "state/recovery");
}

// An empty recovery directory.
static void recovery_directory_make() {
    if (test_path_exists(recovery_directory())) test_directory_remove(recovery_directory());
    mkdir(test_c_string(test_user_path(&files, "state")), 0700);
    CHECK(mkdir(test_c_string(recovery_directory()), 0700) == 0);
}

static String recovery_entry_path(uint64_t owner_id, uint64_t id, const char *suffix) {
    char name[64];
    snprintf(name, sizeof(name), "%016llX-%016llX%s", (unsigned long long)owner_id, (unsigned long long)id, suffix);
    return path_join(recovery_directory(), string_from_c_string(name), &files.arena);
}

static uint64_t check_hash(const uint8_t *bytes, uint64_t size) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint64_t offset = 0; offset < size; offset += 1) hash = (hash ^ bytes[offset]) * 0x100000001B3ull;
    return hash;
}

struct Bytes {
    uint8_t *data;
    uint64_t size;
};

static void put(Bytes *bytes, const void *value, uint64_t size) {
    memcpy(bytes->data + bytes->size, value, size);
    bytes->size += size;
}

static void put_uint32(Bytes *bytes, uint32_t value) {
    put(bytes, &value, sizeof(value));
}

static void put_uint64(Bytes *bytes, uint64_t value) {
    put(bytes, &value, sizeof(value));
}

static void put_identity(Bytes *bytes, const FileIdentity *identity) {
    put_uint64(bytes, identity->device);
    put_uint64(bytes, identity->inode);
    put_uint64(bytes, identity->size);
    put_uint64(bytes, (uint64_t)identity->modified_nanoseconds);
    put_uint32(bytes, identity->mode);
    put_uint32(bytes, identity->is_present ? 1 : 0);
}

// A recovery file of an unsaved document with a record whose hash holds, whatever it claims:
// `claimed_size` as the size of the content, in front of `text`.
static String unsaved_file_make(uint64_t id, String path, FileIdentity identity, String text, uint64_t claimed_size) {
    Bytes bytes = {arena_allocate_array<uint8_t>(&files.arena, 128 + path.size + text.size), 0};
    put(&bytes, "cx unsaved text\n", 16);
    put_uint32(&bytes, 1);
    put_uint32(&bytes, (uint32_t)path.size);
    put_identity(&bytes, &identity);
    put_uint64(&bytes, 1700000000);
    put_uint64(&bytes, claimed_size);
    put_uint64(&bytes, check_hash(text.data, text.size));
    put(&bytes, path.data, path.size);
    put_uint64(&bytes, check_hash(bytes.data, bytes.size));
    put(&bytes, text.data, text.size);
    String recovery_path = recovery_entry_path(DEAD_OWNER_ID, id, ".unsaved");
    CHECK(test_file_write(recovery_path, {bytes.data, bytes.size}));
    return recovery_path;
}

struct SaveRecord {
    uint32_t state;   // 1 intent, 2 created, 3 complete
    uint64_t temporary_device;
    uint64_t temporary_inode;
    FileIdentity expected_identity;
    uint64_t text_size;
    String directory;
    String temporary_name;
    String path;
};

// The record of a save, with a hash that holds, as a dead editor's.
static String save_record_make(uint64_t id, const SaveRecord *record) {
    Bytes bytes = {arena_allocate_array<uint8_t>(&files.arena, 16384), 0};
    put(&bytes, "cx save record \n", 16);
    put_uint32(&bytes, 1);
    put_uint32(&bytes, record->state);
    put_uint64(&bytes, record->temporary_device);
    put_uint64(&bytes, record->temporary_inode);
    put_identity(&bytes, &record->expected_identity);
    put_uint64(&bytes, record->text_size);
    put_uint32(&bytes, (uint32_t)record->directory.size);
    put_uint32(&bytes, (uint32_t)record->temporary_name.size);
    put_uint32(&bytes, (uint32_t)record->path.size);
    put_uint32(&bytes, 0);
    put(&bytes, record->directory.data, record->directory.size);
    put(&bytes, record->temporary_name.data, record->temporary_name.size);
    put(&bytes, record->path.data, record->path.size);
    put_uint64(&bytes, check_hash(bytes.data, bytes.size));
    String record_path = recovery_entry_path(DEAD_OWNER_ID, id, ".save");
    CHECK(test_file_write(record_path, {bytes.data, bytes.size}));
    return record_path;
}

struct Start {
    FileRecoveryOwner owner;
    FileSaveLeftovers leftovers;
    FileDocumentRecoveryList list;
};

// What the job of a start does with the recovery directory, in its order.
static Start start_run(uint32_t recovery_limit) {
    Start start = {};
    CHECK(file_recovery_owner_open(&start.owner) == FileResult::Ok);
    CHECK(file_save_recover_leftovers(&files.arena, &start.leftovers, nullptr) == FileResult::Ok);
    CHECK(file_document_recovery_list(&start.owner, recovery_limit, &files.arena, &start.list, nullptr) == FileResult::Ok);
    return start;
}

static void start_end(Start *start) {
    for (uint32_t index = 0; index < start->list.recovery_count; index += 1) {
        CHECK(file_document_recovery_discard(&start->list.recoveries[index]) == FileResult::Ok);
    }
    file_recovery_owner_close(&start->owner);
}

static uint64_t device_of(const struct stat *status) {
    return (uint64_t)status->st_dev;
}

// A record can be made up by whoever can write to the state directory, with every number right.
// Whatever it says, the editor removes nothing but a file that is named like a temporary file of
// a save and is the very file (device and inode) the record names, or that the record announced
// and nothing was written to; a file under any other name is never removed, and neither is a
// temporary file of another inode.
static void test_made_up_save_records_remove_nothing_of_the_user() {
    test_directory_empty(directory);
    recovery_directory_make();
    String text = string_literal("a file of the user\n");
    String path = path_join(directory, string_literal("notes.txt"), &files.arena);
    String other_path = path_join(directory, string_literal("other.txt"), &files.arena);
    String empty_path = path_join(directory, string_literal("empty.txt"), &files.arena);
    String lookalike_path = path_join(directory, string_literal(".cx-save-0000beef-notes.txt"), &files.arena);
    String empty_lookalike_path = path_join(directory, string_literal(".cx-save-0000feed-notes.txt"), &files.arena);
    String hard_linked_path = path_join(directory, string_literal(".cx-save-0000abcd-notes.txt"), &files.arena);
    String link_target_path = path_join(directory, string_literal("linked.txt"), &files.arena);
    CHECK(test_file_write(path, text) && test_file_write(other_path, text) && test_file_write(empty_path, {}));
    CHECK(test_file_write(lookalike_path, text) && test_file_write(empty_lookalike_path, text));
    CHECK(test_file_write(link_target_path, {}));
    CHECK(link(test_c_string(link_target_path), test_c_string(hard_linked_path)) == 0);
    struct stat status, other_status, empty_status, lookalike_status;
    CHECK(stat(test_c_string(path), &status) == 0 && stat(test_c_string(other_path), &other_status) == 0);
    CHECK(stat(test_c_string(empty_path), &empty_status) == 0 &&
          stat(test_c_string(lookalike_path), &lookalike_status) == 0);
    FileIdentity identity = test_identity(path);

    uint64_t id = 1;
    for (uint32_t state = 1; state <= 3; state += 1) {
        // The names of files of the user as the temporary name, with their own device and inode.
        const String names[] = {string_literal("notes.txt"),
                                string_literal("empty.txt"),
                                string_literal("../notes.txt"),
                                string_literal("."),
                                string_literal(".cx-save-/../notes.txt"),
                                string_literal(".CX-SAVE-0000beef-notes.txt")};
        for (uint32_t name_index = 0; name_index < 6; name_index += 1) {
            SaveRecord record = {};
            record.state = state;
            record.temporary_device = device_of(name_index == 1 ? &empty_status : &status);
            record.temporary_inode = name_index == 1 ? empty_status.st_ino : status.st_ino;
            record.expected_identity = identity;
            record.text_size = name_index == 1 ? 0 : text.size;
            record.directory = directory;
            record.temporary_name = names[name_index];
            record.path = other_path;
            save_record_make(id++, &record);
        }
        // A file named like a temporary file, with another inode than the record names, and with
        // the right inode on another device.
        SaveRecord record = {};
        record.state = state;
        record.temporary_device = device_of(&lookalike_status);
        record.temporary_inode = lookalike_status.st_ino + 1;
        record.expected_identity = identity;
        record.text_size = text.size;
        record.directory = directory;
        record.temporary_name = string_literal(".cx-save-0000beef-notes.txt");
        record.path = path;
        save_record_make(id++, &record);
        record.temporary_device = device_of(&lookalike_status) + 1;
        record.temporary_inode = lookalike_status.st_ino;
        save_record_make(id++, &record);
        // "Complete, and the swap was done": the path holds the inode the record calls the
        // temporary file's, but the name does not hold the file the save expected.
        record.temporary_device = device_of(&status);
        record.temporary_inode = status.st_ino;
        record.expected_identity = test_identity(other_path);
        save_record_make(id++, &record);
    }
    // An announced name ("intent") that holds a file with content, and one that has a second name.
    SaveRecord intent = {};
    intent.state = 1;
    intent.expected_identity = identity;
    intent.directory = directory;
    intent.temporary_name = string_literal(".cx-save-0000feed-notes.txt");
    intent.path = path;
    save_record_make(id++, &intent);
    intent.temporary_name = string_literal(".cx-save-0000abcd-notes.txt");
    save_record_make(id++, &intent);
    uint32_t record_count = (uint32_t)(id - 1);
    CHECK(test_directory_entry_count(recovery_directory()) == record_count);

    FileIdentity before[7] = {test_identity(path),
                              test_identity(other_path),
                              test_identity(empty_path),
                              test_identity(lookalike_path),
                              test_identity(empty_lookalike_path),
                              test_identity(hard_linked_path),
                              test_identity(link_target_path)};
    Start start = start_run(16);
    CHECK(start.leftovers.offered_count == 0 && start.leftovers.removed_count == 0 && start.leftovers.finished_count == 0);
    CHECK(start.leftovers.kept_count == 0 && start.list.recovery_count == 0);
    FileIdentity after[7] = {test_identity(path),
                             test_identity(other_path),
                             test_identity(empty_path),
                             test_identity(lookalike_path),
                             test_identity(empty_lookalike_path),
                             test_identity(hard_linked_path),
                             test_identity(link_target_path)};
    for (uint32_t index = 0; index < 7; index += 1) CHECK(test_identity_is_exactly(&before[index], &after[index]));
    CHECK(test_file_equals(path, text) && test_file_equals(other_path, text) && test_file_equals(lookalike_path, text));
    CHECK(test_directory_entry_count(directory) == 7);
    // The records are gone: none of them is looked at twice.
    start_end(&start);
    CHECK(!test_path_exists(recovery_directory()));

    // What a made-up record can do: the file it names by name, device and inode goes when the
    // record calls it incomplete, and becomes a recovery file first when it calls it complete.
    // Its name starts with ".cx-save-", whatever else the record says.
    recovery_directory_make();
    SaveRecord record = {};
    record.state = 2;
    record.temporary_device = device_of(&lookalike_status);
    record.temporary_inode = lookalike_status.st_ino;
    record.expected_identity = identity;
    record.text_size = text.size;
    record.directory = directory;
    record.temporary_name = string_literal(".cx-save-0000beef-notes.txt");
    record.path = path;
    save_record_make(1, &record);
    struct stat feed_status;
    CHECK(stat(test_c_string(empty_lookalike_path), &feed_status) == 0);
    record.state = 3;
    record.temporary_device = device_of(&feed_status);
    record.temporary_inode = feed_status.st_ino;
    record.temporary_name = string_literal(".cx-save-0000feed-notes.txt");
    save_record_make(2, &record);
    // "Complete, and the swap was done": the path holds the inode the record calls the temporary
    // file's, and the name holds the file the record says the save expected.
    record.temporary_device = device_of(&status);
    record.temporary_inode = status.st_ino;
    record.expected_identity = test_identity(hard_linked_path);
    record.temporary_name = string_literal(".cx-save-0000abcd-notes.txt");
    save_record_make(3, &record);
    start = start_run(16);
    CHECK(start.leftovers.removed_count == 1 && start.leftovers.offered_count == 1 && start.leftovers.finished_count == 1);
    CHECK(!test_path_exists(lookalike_path) && !test_path_exists(empty_lookalike_path) &&
          !test_path_exists(hard_linked_path));
    CHECK(test_directory_entry_count(directory) == 4 && test_file_equals(path, text) && test_file_equals(other_path, text));
    CHECK(test_file_equals(link_target_path, {}) && test_file_equals(empty_path, {}));
    // The complete one is the text of the file, which the listing drops as saved.
    CHECK(start.list.recovery_count == 0 && start.list.saved_count == 1);
    start_end(&start);
    CHECK(!test_path_exists(recovery_directory()));
}

// Records of recovery files that lie, with hashes that hold: about the size of the content, with
// a path that is a pipe, a directory, relative, or holds a newline and bytes that are no UTF-8.
// Only the whole ones are listed; a path is never waited for.
static void test_made_up_recovery_files_are_offered_only_when_whole() {
    test_directory_empty(directory);
    recovery_directory_make();
    String text = string_literal("unsaved text\nof a document\n");
    String pipe_path = path_join(directory, string_literal("pipe"), &files.arena);
    CHECK(mkfifo(test_c_string(pipe_path), 0600) == 0);
    String odd_path = path_join(directory, string_literal("new\nline \xFF\xFE.txt"), &files.arena);
    String long_path = {};
    {
        StringBuilder builder = string_builder_create(PATH_MAX + 16, &files.arena);
        string_builder_append(&builder, directory);
        while (builder.size < PATH_MAX + 8) string_builder_append(&builder, string_literal("/long name"));
        long_path = string_builder_string(&builder);
    }
    FileIdentity none = {};
    uint64_t id = 1;
    // Whole, with paths that name no file to restore into.
    unsaved_file_make(id++, pipe_path, test_identity(pipe_path), text, text.size);
    unsaved_file_make(id++, directory, test_identity(directory), text, text.size);
    unsaved_file_make(id++, odd_path, none, text, text.size);
    unsaved_file_make(id++, long_path, none, text, text.size);
    unsaved_file_make(id++, {}, none, text, text.size);
    unsaved_file_make(id++, {}, none, {}, 0);
    uint32_t whole_count = (uint32_t)(id - 1);
    // Not whole.
    unsaved_file_make(id++, {}, none, text, text.size + 1);
    unsaved_file_make(id++, {}, none, text, text.size - 1);
    unsaved_file_make(id++, {}, none, text, 0);
    unsaved_file_make(id++, {}, none, text, UINT64_MAX);
    unsaved_file_make(id++, {}, none, text, FILE_DOCUMENT_RECOVERY_SIZE_LIMIT + 1);
    unsaved_file_make(id++, string_literal("relative/path.txt"), none, text, text.size);
    unsaved_file_make(id++, string_literal("/zero\0byte.txt"), none, text, text.size);
    uint32_t file_count = (uint32_t)(id - 1);

    uint64_t start_nanoseconds = time_now_nanoseconds();
    Start start = start_run(64);
    double seconds = (double)(time_now_nanoseconds() - start_nanoseconds) / 1.0e9;
    // A pipe that was waited for would never answer.
    CHECK(seconds < TEST_PATIENCE_SECONDS);
    CHECK(start.list.recovery_count == whole_count);
    CHECK(start.list.set_aside_count == file_count - whole_count && start.list.set_aside_failure_count == 0);
    uint32_t odd_count = 0;
    for (uint32_t index = 0; index < start.list.recovery_count; index += 1) {
        const FileDocumentRecovery *recovery = &start.list.recoveries[index];
        FileContent content = {};
        CHECK(file_document_recovery_load(recovery, &content, nullptr) == FileResult::Ok);
        CHECK(string_equals(content.text.bytes, recovery->size == 0 ? String{} : text));
        file_content_destroy(&content);
        if (string_equals(recovery->path, odd_path)) odd_count += 1;
    }
    CHECK(odd_count == 1);
    start_end(&start);
}

// Ten thousand entries: recovery files that are whole, files with their names that hold anything
// else, files of a gigabyte, and names that are not the editor's. A start reads a bounded part of
// it, offers only what is whole, removes nothing whose name is not its own, and later starts get
// through the rest.
static void test_ten_thousand_entries() {
    test_directory_empty(directory);
    recovery_directory_make();
    String text = string_literal("unsaved text\nof a document\n");
    FileIdentity none = {};
    uint32_t whole_count = 40;
    uint32_t junk_count = 6000;
    uint32_t foreign_count = 3960;
    for (uint32_t index = 0; index < whole_count; index += 1) unsaved_file_make(1 + index, {}, none, text, text.size);
    uint8_t junk[512];
    for (uint32_t offset = 0; offset < sizeof(junk); offset += 1) junk[offset] = (uint8_t)(offset * 7);
    for (uint32_t index = 0; index < junk_count; index += 1) {
        String path = recovery_entry_path(DEAD_OWNER_ID, 1000 + index, ".unsaved");
        if (index % 1000 == 1) {
            // A gigabyte that is no recovery file, and one whose record is right but for its size.
            int32_t descriptor = open(test_c_string(path), O_WRONLY | O_CREAT | O_EXCL, 0600);
            CHECK(descriptor >= 0 && ftruncate(descriptor, 1ll << 30) == 0);
            close(descriptor);
        } else {
            CHECK(test_file_write(path, {junk, 1 + index % sizeof(junk)}));
        }
    }
    for (uint32_t index = 0; index < foreign_count; index += 1) {
        char name[64];
        snprintf(name, sizeof(name), index % 2 == 0 ? "notes %u.txt" : "%016X.unsaved", index);
        CHECK(test_file_write(path_join(recovery_directory(), string_from_c_string(name), &files.arena), {junk, 16}));
    }
    CHECK(test_directory_entry_count(recovery_directory()) == whole_count + junk_count + foreign_count);

    uint32_t listed_count = 0;
    uint32_t start_count = 0;
    double longest_seconds = 0.0;
    uint64_t longest_thread_nanoseconds = 0;
    while (start_count < 12) {
        uint64_t used_size = files.arena.used_size;
        uint64_t start_nanoseconds = time_now_nanoseconds();
        uint64_t thread_start_nanoseconds = test_thread_time_nanoseconds();
        Start start = start_run(START_RECOVERY_LIMIT);
        longest_thread_nanoseconds =
            maximum(longest_thread_nanoseconds, test_thread_time_nanoseconds() - thread_start_nanoseconds);
        longest_seconds = maximum(longest_seconds, (double)(time_now_nanoseconds() - start_nanoseconds) / 1.0e9);
        start_count += 1;
        CHECK(start.list.recovery_count <= START_RECOVERY_LIMIT);
        for (uint32_t index = 0; index < start.list.recovery_count; index += 1) {
            FileContent content = {};
            CHECK(file_document_recovery_load(&start.list.recoveries[index], &content, nullptr) == FileResult::Ok);
            CHECK(string_equals(content.text.bytes, text));
            file_content_destroy(&content);
        }
        listed_count += start.list.recovery_count;
        bool is_done = !start.list.has_more && start.list.recovery_count == 0;
        // The user answers "Discard" to each, so that the next start gets to the others.
        start_end(&start);
        files.arena.used_size = used_size;
        if (is_done) break;
    }
    printf("a recovery directory of %u entries: %u starts until nothing is left to ask, the longest %.2f s on the clock "
           "and %.2f s of its thread\n",
           whole_count + junk_count + foreign_count, start_count, longest_seconds,
           (double)longest_thread_nanoseconds / 1.0e9);
    CHECK(listed_count == whole_count);
    // What is not the editor's stays, and what was set aside is within the limits of file.h.
    String unused_path = path_join(recovery_directory(), string_literal("unused"), &files.arena);
    CHECK(test_directory_entry_count(unused_path) <= FILE_RECOVERY_UNUSED_COUNT_LIMIT);
    CHECK(test_directory_entry_count(recovery_directory()) == foreign_count + 1);
    // A bound a busy machine keeps too: each entry costs a bounded number of system calls.
    CHECK((double)longest_thread_nanoseconds / 1.0e9 < 10.0);
}

int main() {
    test_files_begin(&files, TEST_ARENA_SIZE);
    directory = files.directory;
    test_made_up_save_records_remove_nothing_of_the_user();
    test_made_up_recovery_files_are_offered_only_when_whole();
    test_ten_thousand_entries();
    test_files_end(&files);
    return test_finish("file_recovery_hostile_state");
}
