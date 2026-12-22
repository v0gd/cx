#include "file/file_internal.h"
#include "file_test_helpers.h"

// The record a save leaves of its temporary file, and what the next start does with what a killed
// save left: a complete temporary file is offered as a recovery file, an incomplete one removed,
// and nothing that the record does not prove to be the save's is touched.

constexpr uint64_t TEST_ARENA_SIZE = 256ull << 20;

static TestFiles files;
static String directory;
static String path;
static String precious_path;
static const String OLD_TEXT = string_literal("the old text of the file\n");
static const String NEW_TEXT = string_literal("the new text, which the save was writing\nand a second line\n");
static const String PRECIOUS_TEXT = string_literal("a file of the user that nothing here may touch\n");

static String recovery_directory() {
    return path_join(test_user_path(&files, "state"), string_literal("recovery"), &files.arena);
}

static uint32_t recovery_entry_count(const char *suffix, String *entry_path) {
    if (entry_path != nullptr) *entry_path = {};
    DIR *recovery = opendir(test_c_string(recovery_directory()));
    if (recovery == nullptr) return 0;
    uint32_t count = 0;
    for (struct dirent *entry = readdir(recovery); entry != nullptr; entry = readdir(recovery)) {
        String name = {(const uint8_t *)entry->d_name, entry->d_namlen};
        if (!string_ends_with(name, string_from_c_string(suffix))) continue;
        count += 1;
        if (entry_path != nullptr) *entry_path = path_join(recovery_directory(), name, &files.arena);
    }
    closedir(recovery);
    return count;
}

static String concatenate(String first, const char *second) {
    StringBuilder builder = string_builder_create(first.size + strlen(second) + 1, &files.arena);
    string_builder_append(&builder, first);
    string_builder_append(&builder, string_from_c_string(second));
    return string_builder_string(&builder);
}

static uint32_t temporary_file_count(String *temporary_path) {
    String name = {};
    uint32_t count = test_directory_find(&files, directory, ".cx-save-", &name);
    if (temporary_path != nullptr) *temporary_path = count > 0 ? path_join(directory, name, &files.arena) : String{};
    return count;
}

// Saves `text` to `path` in a child process that is an editor of its own: it opens its owner,
// saves with a record, and is killed at `operation_index` of the save.
static TestChildOutcome save_in_killed_editor(String text, FileIdentity expected_identity, uint64_t operation_index) {
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(text, &piece);
    FileSaveRequest request = test_save_request(path, &snapshot, expected_identity);
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    ASSERT(child >= 0);
    if (child == 0) {
        FileRecoveryOwner owner = {};
        if (file_recovery_owner_open(&owner) != FileResult::Ok) _exit(99);
        request.recovery_owner_id = owner.id;
        file_fault = {FileFaultKind::Exit, operation_index};
        FileSaveOutcome outcome;
        FileResult result = file_save(&request, &outcome, nullptr);
        _exit(100 + (int32_t)result);
    }
    return test_child_wait(child);
}

struct Start {
    FileSaveLeftovers leftovers;
    FileDocumentRecoveryList list;
    FileRecoveryOwner owner;
};

// What the job of a start does, in its order.
static Start start_run() {
    Start start = {};
    CHECK(file_recovery_owner_open(&start.owner) == FileResult::Ok);
    CHECK(file_save_recover_leftovers(&files.arena, &start.leftovers, nullptr) == FileResult::Ok);
    CHECK(file_document_recovery_list(&start.owner, 16, &files.arena, &start.list, nullptr) == FileResult::Ok);
    return start;
}

static void start_end(Start *start) {
    for (uint32_t index = 0; index < start->list.recovery_count; index += 1) {
        CHECK(file_document_recovery_discard(&start->list.recoveries[index]) == FileResult::Ok);
    }
    file_recovery_owner_close(&start->owner);
}

static bool recovery_holds(const FileDocumentRecovery *recovery, String text) {
    FileContent content = {};
    if (file_document_recovery_load(recovery, &content, nullptr) != FileResult::Ok) return false;
    bool is_equal = string_equals(content.text.bytes, text);
    file_content_destroy(&content);
    return is_equal;
}

static void files_prepare(bool has_old_file) {
    test_directory_empty(directory);
    if (has_old_file) CHECK(test_file_write(path, OLD_TEXT));
    CHECK(test_file_write(precious_path, PRECIOUS_TEXT));
}

// The operations of a save, with a record and without: the record adds none, so that the fault
// points of every other test are where they were.
static uint64_t save_operation_count(bool has_old_file) {
    uint64_t counts[2] = {};
    for (uint32_t round = 0; round < 2; round += 1) {
        files_prepare(has_old_file);
        FileRecoveryOwner owner = {};
        CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
        Piece piece;
        DocumentSnapshot snapshot = test_snapshot_of_bytes(NEW_TEXT, &piece);
        FileSaveRequest request = test_save_request(path, &snapshot, has_old_file ? test_identity(path) : FileIdentity{});
        request.recovery_owner_id = round == 0 ? owner.id : 0;
        FileSaveOutcome outcome;
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        counts[round] = file_fault_operation_count.load();
        CHECK(test_file_equals(path, NEW_TEXT) && temporary_file_count(nullptr) == 0);
        // A save that ended has no record.
        CHECK(recovery_entry_count(".save", nullptr) == 0);
        file_recovery_owner_close(&owner);
    }
    CHECK(counts[0] == counts[1] && counts[0] >= 8);
    return counts[0];
}

static uint64_t complete_operation_index[2];

static void test_kill_at_every_step_of_a_save() {
    for (uint32_t has_old_file = 0; has_old_file < 2; has_old_file += 1) {
        uint64_t operation_count = save_operation_count(has_old_file == 1);
        uint32_t offered_count = 0;
        uint32_t removed_count = 0;
        uint32_t finished_count = 0;
        uint32_t saved_count = 0;
        for (uint64_t operation_index = 0; operation_index <= operation_count; operation_index += 1) {
            uint64_t used_size = files.arena.used_size;
            files_prepare(has_old_file == 1);
            FileIdentity old_identity = has_old_file == 1 ? test_identity(path) : FileIdentity{};
            TestChildOutcome outcome = save_in_killed_editor(NEW_TEXT, old_identity, operation_index);
            CHECK(outcome.is_killed == (operation_index < operation_count));
            if (operation_index == operation_count) CHECK(outcome.exit_code == 100 + (int32_t)FileResult::Ok);
            bool had_temporary_file = temporary_file_count(nullptr) > 0;

            Start start = start_run();
            // Whatever the step: no temporary file, no record, no lock file of the dead editor, and
            // the file is the old one or the new one.
            CHECK(temporary_file_count(nullptr) == 0);
            CHECK(recovery_entry_count(".save", nullptr) == 0 && recovery_entry_count(".partial", nullptr) == 0);
            bool is_new = test_file_equals(path, NEW_TEXT);
            bool is_old = has_old_file == 1 ? test_file_equals(path, OLD_TEXT) : !test_path_exists(path);
            CHECK(is_new != is_old);
            CHECK(test_file_equals(precious_path, PRECIOUS_TEXT) &&
                  test_directory_entry_count(directory) == (is_old && has_old_file == 0 ? 1u : 2u));
            const FileSaveLeftovers *leftovers = &start.leftovers;
            CHECK(leftovers->kept_count == 0 && !leftovers->has_more);
            CHECK(leftovers->offered_count + leftovers->removed_count + leftovers->finished_count <= 1);
            CHECK((leftovers->offered_count + leftovers->removed_count + leftovers->finished_count == 1) ==
                  had_temporary_file);
            // What was complete and not in place is offered: the text, for the path, against the
            // file the save expected.
            CHECK(start.list.recovery_count == leftovers->offered_count);
            if (leftovers->offered_count == 1) {
                const FileDocumentRecovery *recovery = &start.list.recoveries[0];
                CHECK(is_old && string_equals(recovery->path, path) && recovery_holds(recovery, NEW_TEXT));
                CHECK(test_identity_is_exactly(&recovery->expected_identity, &old_identity));
                if (offered_count == 0) complete_operation_index[has_old_file] = operation_index;
            }
            if (leftovers->removed_count == 1) CHECK(is_old);
            if (leftovers->finished_count == 1) CHECK(is_new && has_old_file == 1);
            offered_count += leftovers->offered_count;
            removed_count += leftovers->removed_count;
            finished_count += leftovers->finished_count;
            saved_count += is_new ? 1 : 0;
            start_end(&start);
            CHECK(!test_path_exists(recovery_directory()));
            arena_rewind(&files.arena, used_size);
        }
        CHECK(offered_count >= 1 && removed_count >= 3 && saved_count >= 1);
        // Between the swap and the removal of the old file there is a step only with an old file.
        CHECK((finished_count >= 1) == (has_old_file == 1));
        printf("a save %s killed at each of its %llu operations: %u times the next start removed an incomplete temporary "
               "file, %u times it offered a complete one, %u times it removed the old file a swap had left\n",
               has_old_file == 1 ? "over a file" : "of a new file", (unsigned long long)operation_count, removed_count,
               offered_count, finished_count);
    }
}

// The sizes of the three strings of a record lie behind 88 bytes of numbers; the strings follow
// at 104: the directory, the name of the temporary file, the path.
static String record_temporary_name(String record) {
    uint32_t directory_size = 0;
    uint32_t name_size = 0;
    memcpy(&directory_size, record.data + 88, 4);
    memcpy(&name_size, record.data + 92, 4);
    return string_slice(record, 104 + directory_size, 104 + directory_size + name_size);
}

static void test_files_that_are_not_the_saves_are_never_touched() {
    // A file with the name of a temporary file that no record names.
    files_prepare(true);
    String stray = path_join(directory, string_literal(".cx-save-0badf00d-notes.txt"), &files.arena);
    CHECK(test_file_write(stray, string_literal("left by something else\n")));
    FileIdentity stray_identity = test_identity(stray);
    Start start = start_run();
    CHECK(start.leftovers.offered_count + start.leftovers.removed_count + start.leftovers.finished_count == 0);
    FileIdentity stray_identity_now = test_identity(stray);
    CHECK(test_identity_is_exactly(&stray_identity, &stray_identity_now));
    CHECK(test_file_equals(stray, string_literal("left by something else\n")));
    start_end(&start);

    // A record that says "complete", and another file under the recorded name: not the file the
    // save made, so it stays, whatever it holds.
    files_prepare(true);
    FileIdentity old_identity = test_identity(path);
    CHECK(save_in_killed_editor(NEW_TEXT, old_identity, complete_operation_index[1]).is_killed);
    String temporary_path = {};
    CHECK(temporary_file_count(&temporary_path) == 1 && recovery_entry_count(".save", nullptr) == 1);
    CHECK(unlink(test_c_string(temporary_path)) == 0);
    CHECK(test_file_write(temporary_path, string_literal("put there by another program\n")));
    start = start_run();
    CHECK(start.leftovers.offered_count + start.leftovers.removed_count + start.leftovers.finished_count == 0);
    CHECK(start.list.recovery_count == 0 && recovery_entry_count(".save", nullptr) == 0);
    CHECK(test_file_equals(temporary_path, string_literal("put there by another program\n")));
    CHECK(test_file_equals(path, OLD_TEXT));
    start_end(&start);

    // The same record, and the temporary file with other bytes of another size: not as the save
    // left it, so it is neither offered as text nor removed.
    files_prepare(true);
    old_identity = test_identity(path);
    CHECK(save_in_killed_editor(NEW_TEXT, old_identity, complete_operation_index[1]).is_killed);
    CHECK(temporary_file_count(&temporary_path) == 1);
    int32_t descriptor = open(test_c_string(temporary_path), O_WRONLY | O_APPEND);
    CHECK(descriptor >= 0 && write(descriptor, "more", 4) == 4 && close(descriptor) == 0);
    start = start_run();
    CHECK(start.leftovers.offered_count == 0 && start.leftovers.removed_count == 0 && start.leftovers.kept_count == 1);
    CHECK(string_equals(start.leftovers.kept_path, temporary_path) && test_path_exists(temporary_path));
    CHECK(start.list.recovery_count == 0 && recovery_entry_count(".save", nullptr) == 0);
    start_end(&start);

    // A record from before the temporary file was made (the kill came at the making): a file
    // with text under that name is somebody else's and stays; an empty one is removed.
    for (uint32_t round = 0; round < 2; round += 1) {
        files_prepare(true);
        old_identity = test_identity(path);
        uint64_t operation_index = 0;
        String record_path = {};
        // The first operation at which a record exists is the making of the temporary file.
        for (; operation_index < complete_operation_index[1]; operation_index += 1) {
            CHECK(save_in_killed_editor(NEW_TEXT, old_identity, operation_index).is_killed);
            if (recovery_entry_count(".save", &record_path) == 1) break;
            test_directory_remove(recovery_directory());
        }
        CHECK(record_path.size > 0 && temporary_file_count(nullptr) == 0);
        String record = test_file_bytes(&files, record_path);
        CHECK(record.size > 112);
        String named_path = path_join(directory, record_temporary_name(record), &files.arena);
        CHECK(string_starts_with(path_file_name(named_path), string_literal(".cx-save-")));
        CHECK(test_file_write(named_path, round == 0 ? string_literal("not empty\n") : String{}));
        start = start_run();
        CHECK(start.leftovers.removed_count == round && start.leftovers.offered_count == 0);
        CHECK(test_path_exists(named_path) == (round == 0) && recovery_entry_count(".save", nullptr) == 0);
        if (round == 0) CHECK(test_file_equals(named_path, string_literal("not empty\n")));
        start_end(&start);
    }

    // The record of an editor that runs is its own: nothing of its save is touched.
    files_prepare(true);
    old_identity = test_identity(path);
    CHECK(save_in_killed_editor(NEW_TEXT, old_identity, complete_operation_index[1]).is_killed);
    String record_path = {};
    CHECK(temporary_file_count(&temporary_path) == 1 && recovery_entry_count(".save", &record_path) == 1);
    FileRecoveryOwner running = {};
    CHECK(file_recovery_owner_open(&running) == FileResult::Ok);
    StringBuilder running_name = string_builder_create(64, &files.arena);
    string_builder_append_hexadecimal(&running_name, running.id, 16);
    string_builder_append(&running_name, string_slice(path_file_name(record_path), 16, path_file_name(record_path).size));
    String running_record_path = path_join(recovery_directory(), string_builder_string(&running_name), &files.arena);
    CHECK(rename(test_c_string(record_path), test_c_string(running_record_path)) == 0);
    start = start_run();
    CHECK(start.leftovers.offered_count + start.leftovers.removed_count == 0 && start.list.recovery_count == 0);
    CHECK(test_path_exists(running_record_path) && test_file_equals(temporary_path, NEW_TEXT));
    start_end(&start);
    // It dies: now the next start offers what it left.
    file_recovery_owner_abandon(&running);
    start = start_run();
    CHECK(start.leftovers.offered_count == 1 && start.list.recovery_count == 1 && temporary_file_count(nullptr) == 0);
    CHECK(recovery_holds(&start.list.recoveries[0], NEW_TEXT) && test_file_equals(path, OLD_TEXT));
    start_end(&start);
    CHECK(test_file_equals(precious_path, PRECIOUS_TEXT));
}

// A record that is cut anywhere or differs in any bit is no record: it goes, and nothing else does.
static void test_damaged_records_prove_nothing() {
    files_prepare(true);
    FileIdentity old_identity = test_identity(path);
    CHECK(save_in_killed_editor(NEW_TEXT, old_identity, complete_operation_index[1]).is_killed);
    String temporary_path = {};
    String record_path = {};
    CHECK(temporary_file_count(&temporary_path) == 1 && recovery_entry_count(".save", &record_path) == 1);
    String record = test_file_bytes(&files, record_path);
    CHECK(record.size > 112 && record.size < 4096);
    uint8_t *damaged = arena_allocate_array<uint8_t>(&files.arena, record.size + 1);
    FileIdentity temporary_identity = test_identity(temporary_path);
    FileIdentity file_identity = test_identity(path);
    uint32_t round_count = 0;
    uint64_t failure_count = test_failure_count;
    for (uint64_t size = 0; size <= record.size + 1; size += 1) {
        // Every length but the right one; then, at the right length, every bit.
        uint32_t bit_count = size == record.size ? (uint32_t)record.size * 8 : 1;
        for (uint32_t bit = 0; bit < bit_count; bit += 1) {
            memcpy(damaged, record.data, minimum(size, record.size));
            if (size > record.size) damaged[record.size] = 0;
            if (size == record.size) damaged[bit / 8] ^= (uint8_t)(1u << (bit % 8));
            CHECK(test_file_write(record_path, {damaged, size}));
            FileSaveLeftovers leftovers = {};
            CHECK(file_save_recover_leftovers(&files.arena, &leftovers, nullptr) == FileResult::Ok);
            CHECK(leftovers.offered_count + leftovers.removed_count + leftovers.finished_count + leftovers.kept_count == 0);
            CHECK(!test_path_exists(record_path) && recovery_entry_count(".unsaved", nullptr) == 0);
            FileIdentity temporary_identity_now = test_identity(temporary_path);
            FileIdentity file_identity_now = test_identity(path);
            CHECK(test_identity_is_exactly(&temporary_identity, &temporary_identity_now));
            CHECK(test_identity_is_exactly(&file_identity, &file_identity_now));
            round_count += 1;
            if (test_failure_count != failure_count) {
                printf("a record of %llu bytes cut to %llu, bit %u\n", (unsigned long long)record.size,
                       (unsigned long long)size, bit);
                failure_count = test_failure_count;
            }
        }
    }
    CHECK(round_count > 2000);
    CHECK(test_file_equals(temporary_path, NEW_TEXT) && test_file_equals(path, OLD_TEXT));
    CHECK(test_file_equals(precious_path, PRECIOUS_TEXT));
    // The record as it was is still one.
    CHECK(test_file_write(record_path, record));
    Start start = start_run();
    CHECK(start.leftovers.offered_count == 1 && start.list.recovery_count == 1 && temporary_file_count(nullptr) == 0);
    start_end(&start);

    // A record that is whole and names something that is no temporary file of a save: never.
    FileRecoveryOwner dead = {};
    CHECK(file_recovery_owner_open(&dead) == FileResult::Ok);
    int32_t directory_descriptor = open(test_c_string(directory), O_RDONLY | O_DIRECTORY);
    CHECK(directory_descriptor >= 0);
    struct stat precious_status;
    CHECK(stat(test_c_string(precious_path), &precious_status) == 0);
    FileSaveRecord forged;
    FileIdentity none = {};
    file_save_record_begin(&forged, dead.id, directory_descriptor, path, &none);
    CHECK(forged.descriptor >= 0);
    file_save_record_write(&forged, FileSaveRecordState::Created, "precious.txt", &precious_status, 0);
    close(forged.descriptor);
    close(forged.directory_descriptor);
    close(directory_descriptor);
    file_recovery_owner_abandon(&dead);
    CHECK(recovery_entry_count(".save", nullptr) == 1);
    start = start_run();
    CHECK(start.leftovers.removed_count == 0 && recovery_entry_count(".save", nullptr) == 0);
    CHECK(test_file_equals(precious_path, PRECIOUS_TEXT));
    start_end(&start);
}

// Names of records that are no files: a start neither follows nor waits for any of them.
static void test_names_of_records_that_are_no_files() {
    files_prepare(true);
    FileRecoveryOwner dead = {};
    CHECK(file_recovery_owner_open(&dead) == FileResult::Ok);
    StringBuilder prefix = string_builder_create(64, &files.arena);
    string_builder_append_hexadecimal(&prefix, dead.id, 16);
    String link_path =
        path_join(recovery_directory(), concatenate(string_builder_string(&prefix), "-00000000000000A1.save"), &files.arena);
    String pipe_path =
        path_join(recovery_directory(), concatenate(string_builder_string(&prefix), "-00000000000000A2.save"), &files.arena);
    String directory_path =
        path_join(recovery_directory(), concatenate(string_builder_string(&prefix), "-00000000000000A3.save"), &files.arena);
    CHECK(symlink(test_c_string(precious_path), test_c_string(link_path)) == 0);
    CHECK(mkfifo(test_c_string(pipe_path), 0600) == 0);
    CHECK(mkdir(test_c_string(directory_path), 0700) == 0);
    file_recovery_owner_abandon(&dead);

    uint64_t start_nanoseconds = test_thread_time_nanoseconds();
    Start start = start_run();
    CHECK(test_thread_time_nanoseconds() - start_nanoseconds < 1000000000);
    const FileSaveLeftovers *leftovers = &start.leftovers;
    CHECK(leftovers->offered_count + leftovers->removed_count + leftovers->finished_count + leftovers->kept_count == 0);
    CHECK(start.list.recovery_count == 0);
    CHECK(test_file_equals(precious_path, PRECIOUS_TEXT));
    struct stat status;
    CHECK(lstat(test_c_string(precious_path), &status) == 0 && S_ISREG(status.st_mode) && status.st_nlink == 1);
    start_end(&start);
    test_directory_remove(recovery_directory());
}

// A complete temporary file that is too large for a recovery file stays where it is, and the
// start says where.
static void test_large_complete_temporary_file_is_kept() {
    files_prepare(true);
    uint64_t size = FILE_DOCUMENT_RECOVERY_SIZE_LIMIT + 4096;
    uint8_t *bytes = memory_reserve(size);
    memset(bytes, 'x', size);
    for (uint64_t offset = 63; offset < size; offset += 64) bytes[offset] = '\n';
    FileIdentity old_identity = test_identity(path);
    // The steps of a save do not depend on its size, apart from one write and one read per MB.
    uint64_t transfer_count = (size + (1ull << 20) - 1) >> 20;
    uint64_t operation_index = complete_operation_index[1] + 2 * (transfer_count - 1);
    CHECK(save_in_killed_editor({bytes, size}, old_identity, operation_index).is_killed);
    String temporary_path = {};
    CHECK(temporary_file_count(&temporary_path) == 1 && recovery_entry_count(".save", nullptr) == 1);
    CHECK(test_identity(temporary_path).size == size);
    Start start = start_run();
    CHECK(start.leftovers.kept_count == 1 && start.leftovers.offered_count == 0 && start.leftovers.removed_count == 0);
    CHECK(string_equals(start.leftovers.kept_path, temporary_path) && test_identity(temporary_path).size == size);
    CHECK(start.list.recovery_count == 0 && recovery_entry_count(".save", nullptr) == 0);
    CHECK(test_file_equals(path, OLD_TEXT));
    start_end(&start);
    memory_release(bytes, size);
}

// What a record costs a save.
static void test_cost_of_a_record() {
    files_prepare(true);
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    constexpr uint32_t SAVE_COUNT = 40;
    uint64_t nanoseconds[2] = {};
    for (uint32_t round = 0; round < 2 * SAVE_COUNT; round += 1) {
        Piece piece;
        DocumentSnapshot snapshot = test_snapshot_of_bytes(round % 4 < 2 ? NEW_TEXT : OLD_TEXT, &piece);
        FileSaveRequest request = test_save_request(path, &snapshot, test_identity(path));
        request.recovery_owner_id = round % 2 == 0 ? owner.id : 0;
        FileSaveOutcome outcome;
        uint64_t start_nanoseconds = test_thread_time_nanoseconds();
        CHECK(file_save(&request, &outcome, nullptr) == FileResult::Ok);
        nanoseconds[round % 2] += test_thread_time_nanoseconds() - start_nanoseconds;
    }
    double with_record = (double)nanoseconds[0] / SAVE_COUNT / 1000.0;
    double without_record = (double)nanoseconds[1] / SAVE_COUNT / 1000.0;
    printf("a save of a small file: %.0f microseconds of its thread with a record, %.0f without\n", with_record,
           without_record);
    // The record is a dozen small system calls beside the forced writes of the save.
    CHECK(with_record < without_record + 2000.0);
    CHECK(recovery_entry_count(".save", nullptr) == 0);
    file_recovery_owner_close(&owner);
    CHECK(!test_path_exists(recovery_directory()));
}

int main() {
    test_files_begin(&files, TEST_ARENA_SIZE);
    directory = test_path(&files, "project");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    path = path_join(directory, string_literal("notes.txt"), &files.arena);
    precious_path = path_join(directory, string_literal("precious.txt"), &files.arena);
    test_kill_at_every_step_of_a_save();
    test_files_that_are_not_the_saves_are_never_touched();
    test_damaged_records_prove_nothing();
    test_names_of_records_that_are_no_files();
    test_large_complete_temporary_file_is_kept();
    test_cost_of_a_record();
    test_files_end(&files);
    return test_finish("file_save_record");
}
