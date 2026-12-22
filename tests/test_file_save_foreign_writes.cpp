#include <cstdio>
#include <cstdlib>

#include "file_test_helpers.h"
#include "test.h"

// Another program writes the file while file_save runs. The save runs in a child process that
// waits before every system call from a chosen one on (FileFaultKind::Wait); the test writes the
// file at one or two of those waits, by replacing it or in place, and lets the child go on.
//
// A save that was not told to overwrite a changed file never does: whenever the writes come, the
// path ends up with what the other program wrote last, and nothing else is left in the directory.
// And a change that came before the save's last look at the file is found without the path ever
// holding the new content, not even for a moment.

enum struct ForeignWrite : uint8_t {
    Replace,   // a new file is renamed over the path
    InPlace,   // the file at the path is emptied and written
};

constexpr uint32_t NO_WAIT = UINT32_MAX;

static TestFiles files;
static String directory;
static String path;
static String old_text;
static String saved_text;

static bool foreign_write(String content, ForeignWrite kind) {
    if (kind == ForeignWrite::InPlace) {
        int32_t descriptor = open(test_c_string(path), O_WRONLY | O_TRUNC);
        if (descriptor < 0) return false;
        bool is_written = write(descriptor, content.data, content.size) == (ssize_t)content.size;
        close(descriptor);
        return is_written;
    }
    String other_path = path_join(directory, string_literal("written-by-another-program"), &files.arena);
    return test_file_write(other_path, content) && rename(test_c_string(other_path), test_c_string(path)) == 0;
}

struct InterleavedSave {
    FileResult result;
    bool has_ended;                // the child returned from file_save
    uint32_t wait_count;
    // Waits after the first foreign write at which the path held what was being saved.
    uint32_t saved_text_wait_count;
};

// Saves `saved_text` over the file in a child that waits before every operation from
// `first_operation` on. The foreign writes happen at the waits `first_write_wait` and
// `second_write_wait`, counted from 0; NO_WAIT for none.
static InterleavedSave save_with_foreign_writes(uint64_t first_operation, uint32_t first_write_wait, ForeignWrite first_kind,
                                                uint32_t second_write_wait, ForeignWrite second_kind) {
    InterleavedSave save = {};
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(saved_text, &piece);
    FileSaveRequest request = test_save_request(path, &snapshot, test_identity(path));
    int32_t arrived[2];
    int32_t go_on[2];
    ASSERT(pipe(arrived) == 0 && pipe(go_on) == 0);
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    ASSERT(child >= 0);
    if (child == 0) {
        close(arrived[0]);
        close(go_on[1]);
        file_fault = {FileFaultKind::Wait, first_operation};
        file_fault_wait_descriptors[0] = arrived[1];
        file_fault_wait_descriptors[1] = go_on[0];
        FileSaveOutcome outcome;
        FileResult result = file_save(&request, &outcome, nullptr);
        _exit(100 + (int32_t)result);
    }
    close(arrived[1]);
    close(go_on[0]);
    bool has_written = false;
    for (;;) {
        // The read ends without a byte when the child has ended.
        uint8_t byte = 0;
        ssize_t read_size;
        do {
            read_size = read(arrived[0], &byte, 1);
        } while (read_size < 0 && errno == EINTR);
        if (read_size != 1) break;
        if (has_written && test_file_equals(path, saved_text)) save.saved_text_wait_count += 1;
        if (save.wait_count == first_write_wait) {
            CHECK(foreign_write(string_literal("written by another program first\n"), first_kind));
            has_written = true;
        }
        if (save.wait_count == second_write_wait) {
            CHECK(foreign_write(string_literal("written by another program second, and longer\n"), second_kind));
            has_written = true;
        }
        save.wait_count += 1;
        CHECK(write(go_on[1], &byte, 1) == 1);
    }
    close(arrived[0]);
    close(go_on[1]);
    TestChildOutcome outcome = test_child_wait(child);
    save.has_ended = outcome.exit_code >= 100;
    if (save.has_ended) save.result = (FileResult)(outcome.exit_code - 100);
    return save;
}

static void prepare_file() {
    test_directory_empty(directory);
    CHECK(test_file_write(path, old_text));
}

static const char *kind_name(ForeignWrite kind) {
    return kind == ForeignWrite::Replace ? "replace" : "in place";
}

static void test_one_foreign_write(uint64_t operation_count) {
    for (uint32_t kind_index = 0; kind_index < 2; kind_index += 1) {
        ForeignWrite kind = (ForeignWrite)kind_index;
        uint32_t overwritten_count = 0;
        uint32_t shown_count = 0;
        for (uint64_t operation = 0; operation < operation_count; operation += 1) {
            prepare_file();
            InterleavedSave save = save_with_foreign_writes(operation, 0, kind, NO_WAIT, kind);
            CHECK(save.has_ended && (save.result == FileResult::Ok || save.result == FileResult::ChangedOnDisk));
            bool is_kept = test_file_equals(path, string_literal("written by another program first\n"));
            overwritten_count += is_kept ? 0 : 1;
            shown_count += save.saved_text_wait_count > 0 ? 1 : 0;
            if (!is_kept || test_directory_entry_count(directory) != 1) {
                fprintf(stderr, "  one write (%s) before operation %llu of %llu\n", kind_name(kind),
                        (unsigned long long)operation, (unsigned long long)operation_count);
            }
            CHECK(test_directory_entry_count(directory) == 1);
        }
        CHECK(overwritten_count == 0);
        // Only a write between the last look and the swap is found after the swap.
        CHECK(shown_count <= 1);
    }
}

static void test_two_foreign_writes(uint64_t operation_count) {
    constexpr uint32_t SECOND_WRITE_DISTANCE_LIMIT = 4;
    uint32_t run_count = 0;
    for (uint64_t operation = 0; operation < operation_count; operation += 1) {
        for (uint32_t distance = 1; distance <= SECOND_WRITE_DISTANCE_LIMIT; distance += 1) {
            for (uint32_t kinds = 0; kinds < 4; kinds += 1) {
                ForeignWrite first_kind = (ForeignWrite)(kinds & 1);
                ForeignWrite second_kind = (ForeignWrite)(kinds >> 1);
                prepare_file();
                InterleavedSave save = save_with_foreign_writes(operation, 0, first_kind, distance, second_kind);
                CHECK(save.has_ended && (save.result == FileResult::Ok || save.result == FileResult::ChangedOnDisk));
                // A save that ended before the second wait left the first write in place.
                String expected = save.wait_count > distance
                                      ? string_literal("written by another program second, and longer\n")
                                      : string_literal("written by another program first\n");
                bool is_kept = test_file_equals(path, expected);
                CHECK(is_kept);
                CHECK(test_directory_entry_count(directory) == 1);
                if (!is_kept || test_directory_entry_count(directory) != 1) {
                    fprintf(stderr, "  writes (%s, then %s) before operations %llu and %llu of %llu\n",
                            kind_name(first_kind), kind_name(second_kind), (unsigned long long)operation,
                            (unsigned long long)(operation + distance), (unsigned long long)operation_count);
                }
                run_count += 1;
            }
        }
    }
    printf("two foreign writes: %u saves\n", run_count);
}

int main() {
    test_files_begin(&files, 16ull << 20);
    directory = test_path(&files, "work");
    CHECK(mkdir(test_c_string(directory), 0755) == 0);
    path = path_join(directory, string_literal("file.txt"), &files.arena);
    old_text = string_literal("the file as it was loaded\n");
    saved_text = string_literal("what the editor saves\n");

    // What an undisturbed save does, to learn which operations there are.
    prepare_file();
    FileSaveOutcome outcome = {};
    CHECK(test_save_text(path, saved_text, test_identity(path), false, &outcome) == FileResult::Ok);
    uint64_t operation_count = file_fault_operation_count.load();
    CHECK(operation_count > 8 && test_file_equals(path, saved_text));

    test_one_foreign_write(operation_count);
    test_two_foreign_writes(operation_count);

    test_files_end(&files);
    return test_finish("file_save_foreign_writes");
}
