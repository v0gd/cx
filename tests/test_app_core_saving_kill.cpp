#include <cstdio>
#include <cstdlib>
#include <mach-o/dyld.h>
#include <spawn.h>

#include "file_test_helpers.h"
#include "test.h"

// The application is killed while it saves. The cx program runs headless as a child process on a
// script that inserts a line at the start of the file and saves, again and again, and gets SIGKILL
// at a random moment. Whenever that is, the file holds one of the contents that were saved,
// complete; beside it lies at most the temporary file of the save that was cut off; and nothing
// was written anywhere but the directory of the file and CX_USER_DIRECTORY. The start after the
// kill (what its job does: file_save_recover_leftovers, file_document_recovery_list) leaves no
// temporary file: one that held all that was being saved is offered as a recovery file, with one
// of the saved contents, and any other is removed.
//
// In the second half of the rounds the file has a second name, so that every save is a rewrite in
// place (file/file.h). That is the one way a file may be left damaged, and then a recovery file
// holds one of the saved contents, complete. Every byte of the file moves with every save, so a
// rewrite that is cut off does leave it damaged.

extern char **environ;

constexpr uint32_t BASE_LINE_COUNT = 40000;
constexpr uint32_t SAVE_COUNT = 400;

static TestFiles files;
static String work_directory;
static String home_directory;
static String file_path;
static String second_name_path;
static String program_path;
// The file after k saves is the first k inserted lines and the base.
static String base_content;
static String inserted_content;
static uint64_t inserted_sizes[SAVE_COUNT + 1];

static void create_contents() {
    StringBuilder base = string_builder_create(64ull * BASE_LINE_COUNT, &files.arena);
    for (uint32_t line = 0; line < BASE_LINE_COUNT; line += 1) {
        string_builder_append(&base, string_literal("base line "));
        string_builder_append_uint64(&base, line);
        string_builder_append(&base, string_literal(" of the file that is saved again and again\n"));
    }
    StringBuilder inserted = string_builder_create(32ull * SAVE_COUNT, &files.arena);
    for (uint32_t save = 0; save < SAVE_COUNT; save += 1) {
        string_builder_append(&inserted, string_literal("inserted line "));
        string_builder_append_uint64(&inserted, save);
        string_builder_append_byte(&inserted, '\n');
        inserted_sizes[save + 1] = inserted.size;
    }
    CHECK(!base.is_truncated && !inserted.is_truncated);
    base_content = string_builder_string(&base);
    inserted_content = string_builder_string(&inserted);
}

// Which of the saved contents `path` holds, or INVALID_INDEX when it holds none of them.
static uint32_t saved_content_index(String path) {
    struct stat status;
    if (stat(test_c_string(path), &status) != 0) return INVALID_INDEX;
    for (uint32_t index = 0; index <= SAVE_COUNT; index += 1) {
        if (inserted_sizes[index] + base_content.size != (uint64_t)status.st_size) continue;
        uint64_t used_size = files.arena.used_size;
        StringBuilder expected = string_builder_create((uint64_t)status.st_size, &files.arena);
        string_builder_append(&expected, {inserted_content.data, inserted_sizes[index]});
        string_builder_append(&expected, base_content);
        bool is_equal = !expected.is_truncated && test_file_equals(path, string_builder_string(&expected));
        arena_rewind(&files.arena, used_size);
        return is_equal ? index : INVALID_INDEX;
    }
    return INVALID_INDEX;
}

static String create_script(bool is_rewrite_in_place) {
    StringBuilder script = string_builder_create(128ull * SAVE_COUNT + 64, &files.arena);
    string_builder_append(&script, string_literal("key Command+Up\n"));
    for (uint32_t save = 0; save < SAVE_COUNT; save += 1) {
        string_builder_append(&script, string_literal("text inserted line "));
        string_builder_append_uint64(&script, save);
        string_builder_append(&script, string_literal("\nkey Return\nkey Command+S\nwait\n"));
        if (is_rewrite_in_place) string_builder_append(&script, string_literal("answer Rewrite in place\nwait\n"));
    }
    String path = test_path(&files, is_rewrite_in_place ? "rewrite.script" : "replace.script");
    CHECK(test_file_write(path, string_builder_string(&script)));
    return path;
}

// The child gets the environment of the test with HOME pointing to an empty directory and without
// Guard Malloc, under which the program would spend the round starting.
static pid_t start_program(String script_path) {
    static char home_variable[PATH_MAX + 8];
    static char *child_environment[1024];
    uint32_t count = 0;
    snprintf(home_variable, sizeof(home_variable), "HOME=%s", test_c_string(home_directory));
    child_environment[count++] = home_variable;
    for (char **variable = environ; *variable != nullptr && count < 1000; variable += 1) {
        bool is_left_out = strncmp(*variable, "HOME=", 5) == 0 || strncmp(*variable, "DYLD_INSERT_LIBRARIES=", 22) == 0 ||
                           strncmp(*variable, "CX_GUARD_MEMORY=", 16) == 0;
        if (!is_left_out) child_environment[count++] = *variable;
    }
    child_environment[count] = nullptr;
    char headless[] = "--headless";
    char size_option[] = "--size";
    char size[] = "800x400";
    char scale_option[] = "--scale";
    char scale[] = "1";
    char script_option[] = "--script";
    char *arguments[] = {(char *)(uintptr_t)test_c_string(program_path),
                         headless,
                         size_option,
                         size,
                         scale_option,
                         scale,
                         script_option,
                         (char *)(uintptr_t)test_c_string(script_path),
                         (char *)(uintptr_t)test_c_string(file_path),
                         nullptr};
    pid_t child = 0;
    if (posix_spawn(&child, test_c_string(program_path), nullptr, nullptr, arguments, child_environment) != 0) return -1;
    return child;
}

static bool is_hexadecimal(const char *text, uint32_t count) {
    for (uint32_t index = 0; index < count; index += 1) {
        bool is_digit = (text[index] >= '0' && text[index] <= '9') || (text[index] >= 'a' && text[index] <= 'f') ||
                        (text[index] >= 'A' && text[index] <= 'F');
        if (!is_digit) return false;
    }
    return true;
}

// Which of the saved contents `bytes` are, or INVALID_INDEX.
static uint32_t saved_content_index_of_bytes(String bytes) {
    for (uint32_t index = 0; index <= SAVE_COUNT; index += 1) {
        if (inserted_sizes[index] + base_content.size != bytes.size) continue;
        bool is_equal = memcmp(bytes.data, inserted_content.data, inserted_sizes[index]) == 0 &&
                        memcmp(bytes.data + inserted_sizes[index], base_content.data, base_content.size) == 0;
        return is_equal ? index : INVALID_INDEX;
    }
    return INVALID_INDEX;
}

static uint32_t temporary_file_count() {
    String name = {};
    return test_directory_find(&files, work_directory, ".cx-save-", &name);
}

struct RoundResult {
    uint32_t content_index;       // of the file, or INVALID_INDEX for a file that is damaged
    uint32_t temporary_count;     // temporary files of file_save left in the directory
    uint32_t offered_count;       // of those, what the next start offered as a recovery file
    uint32_t record_count;        // records of saves in the recovery directory
    uint32_t recovery_count;      // content files left in the recovery directory
    bool has_saved_recovery;      // one of them holds a saved content
    bool is_clean;                // nothing lies anywhere that file/file.h does not name
};

// Looks at what the killed program left, and removes it.
static RoundResult inspect_and_clean(bool has_second_name) {
    RoundResult result = {};
    result.is_clean = true;
    result.content_index = saved_content_index(file_path);

    DIR *directory = opendir(test_c_string(work_directory));
    CHECK(directory != nullptr);
    for (struct dirent *entry = readdir(directory); directory != nullptr && entry != nullptr; entry = readdir(directory)) {
        const char *name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, "file.txt") == 0) continue;
        if (has_second_name && strcmp(name, "second-name.txt") == 0) continue;
        bool is_temporary = strncmp(name, ".cx-save-", 9) == 0 && strlen(name) == 9 + 8 + 1 + 8 &&
                            is_hexadecimal(name + 9, 8) && strcmp(name + 17, "-file.txt") == 0;
        if (is_temporary) {
            result.temporary_count += 1;
            // Left for the start below, unless every save is a rewrite in place, which makes none.
            if (!has_second_name) continue;
        } else {
            result.is_clean = false;
            fprintf(stderr, "left in the directory of the file: %s\n", name);
        }
        CHECK(unlinkat(dirfd(directory), name, 0) == 0);
    }
    if (directory != nullptr) closedir(directory);

    if (test_directory_entry_count(home_directory) != 0) {
        result.is_clean = false;
        fprintf(stderr, "something was written to the home directory\n");
    }

    String recovery_directory = test_user_path(&files, "state/recovery");
    DIR *recoveries = opendir(test_c_string(recovery_directory));
    for (struct dirent *entry = recoveries != nullptr ? readdir(recoveries) : nullptr; entry != nullptr;
         entry = readdir(recoveries)) {
        const char *name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        uint64_t name_size = strlen(name);
        bool is_content = name_size > 8 && strcmp(name + name_size - 8, ".content") == 0;
        // The record of the path is written under the name "<id>.path.partial" first (file/file_internal.h).
        bool is_path = (name_size > 5 && strcmp(name + name_size - 5, ".path") == 0) ||
                       (name_size > 13 && strcmp(name + name_size - 13, ".path.partial") == 0);
        // The lock file of the editor that was killed, and the record of the save it was in
        // (file/file.h): the start below takes both away.
        bool is_owner = name_size == 16 + 6 && is_hexadecimal(name, 16) && strcmp(name + 16, ".owner") == 0;
        bool is_save_record = name_size == 16 + 1 + 16 + 5 && is_hexadecimal(name, 16) && name[16] == '-' &&
                              is_hexadecimal(name + 17, 16) && strcmp(name + 33, ".save") == 0;
        if (is_owner || is_save_record) {
            result.record_count += is_save_record ? 1 : 0;
            continue;
        }
        if (is_content) {
            result.recovery_count += 1;
            String path = path_join(recovery_directory, string_from_c_string(name), &files.arena);
            if (saved_content_index(path) != INVALID_INDEX) result.has_saved_recovery = true;
        } else if (!is_path) {
            result.is_clean = false;
            fprintf(stderr, "left in the recovery directory: %s\n", name);
        }
        CHECK(unlinkat(dirfd(recoveries), name, 0) == 0);
    }
    if (recoveries != nullptr) closedir(recoveries);
    CHECK(result.record_count <= 1);

    // The next start. A temporary file without a record is one that a save made before the editor
    // had its lock, which the first frames of a start are: it stays, as it always did.
    FileSaveLeftovers leftovers = {};
    FileDocumentRecoveryList list = {};
    FileRecoveryOwner owner = {};
    CHECK(file_recovery_owner_open(&owner) == FileResult::Ok);
    CHECK(file_save_recover_leftovers(&files.arena, &leftovers, nullptr) == FileResult::Ok);
    CHECK(file_document_recovery_list(&owner, 16, &files.arena, &list, nullptr) == FileResult::Ok);
    CHECK(leftovers.kept_count == 0 && list.set_aside_count == 0 && list.recovery_count == leftovers.offered_count);
    CHECK(temporary_file_count() == (result.record_count == 0 ? result.temporary_count : 0u) || has_second_name);
    CHECK(saved_content_index(file_path) == result.content_index);
    for (uint32_t index = 0; index < list.recovery_count; index += 1) {
        FileContent content = {};
        CHECK(string_equals(list.recoveries[index].path, file_path));
        CHECK(file_document_recovery_load(&list.recoveries[index], &content, nullptr) == FileResult::Ok);
        CHECK(saved_content_index_of_bytes(content.text.bytes) != INVALID_INDEX);
        file_content_destroy(&content);
        CHECK(file_document_recovery_discard(&list.recoveries[index]) == FileResult::Ok);
        result.offered_count += 1;
    }
    file_recovery_owner_close(&owner);
    if (!has_second_name) {
        CHECK(!test_path_exists(recovery_directory));
        String name = {};
        while (test_directory_find(&files, work_directory, ".cx-save-", &name) > 0) {
            CHECK(unlink(test_c_string(path_join(work_directory, name, &files.arena))) == 0);
        }
    } else {
        test_directory_remove(recovery_directory);
    }
    return result;
}

static void run_rounds(uint64_t seed, uint32_t round_count, uint32_t delay_limit_milliseconds, bool is_rewrite_in_place) {
    String script_path = create_script(is_rewrite_in_place);
    uint32_t saved_round_count = 0;
    uint32_t temporary_round_count = 0;
    uint32_t offered_round_count = 0;
    uint32_t unrecorded_round_count = 0;
    uint32_t damaged_round_count = 0;
    uint32_t recovery_round_count = 0;
    uint32_t highest_content_index = 0;
    uint64_t delay_limit_microseconds = (uint64_t)delay_limit_milliseconds * 1000;
    uint64_t rounds_start = time_now_nanoseconds();
    for (uint32_t round = 0;; round += 1) {
        if (round >= round_count) {
            // On a busy machine the program can take longer to start than every delay lasted, so
            // that no round was killed while it saved. Then rounds with longer delays are added.
            if (round_count < 20 || saved_round_count > 0 || test_seconds_since(rounds_start) > TEST_PATIENCE_SECONDS) break;
            delay_limit_microseconds = minimum<uint64_t>(delay_limit_microseconds * 2, 20000000);
        }
        uint64_t used_size = files.arena.used_size;
        CHECK(test_file_write(file_path, base_content));
        if (is_rewrite_in_place) CHECK(link(test_c_string(file_path), test_c_string(second_name_path)) == 0);
        pid_t child = start_program(script_path);
        CHECK(child > 0);
        if (child <= 0) return;
        usleep((useconds_t)(random_next(&seed) % delay_limit_microseconds));
        kill(child, SIGKILL);
        TestChildOutcome outcome = test_child_wait(child);
        // A program that ran through its script before the signal came has saved everything.
        CHECK(outcome.is_killed || outcome.exit_code == 0);

        RoundResult result = inspect_and_clean(is_rewrite_in_place);
        CHECK(result.is_clean);
        CHECK(result.temporary_count <= 1);
        if (is_rewrite_in_place) {
            // Both names are still the one file, and a damaged file has its content in a recovery file.
            struct stat status;
            CHECK(stat(test_c_string(second_name_path), &status) == 0 && status.st_nlink == 2);
            CHECK(result.temporary_count == 0);
            CHECK(result.content_index != INVALID_INDEX || result.has_saved_recovery);
            CHECK(unlink(test_c_string(second_name_path)) == 0);
        } else {
            CHECK(result.content_index != INVALID_INDEX);
            CHECK(result.recovery_count == 0);
        }
        if (!outcome.is_killed) CHECK(result.content_index == SAVE_COUNT);
        if (result.content_index == INVALID_INDEX) {
            damaged_round_count += 1;
        } else {
            saved_round_count += result.content_index > 0 ? 1 : 0;
            highest_content_index = maximum(highest_content_index, result.content_index);
        }
        temporary_round_count += result.temporary_count;
        offered_round_count += result.offered_count;
        unrecorded_round_count += result.temporary_count > 0 && result.record_count == 0 ? 1 : 0;
        recovery_round_count += result.recovery_count > 0 ? 1 : 0;
        arena_rewind(&files.arena, used_size);
    }
    printf("%s: %u rounds, killed within %u ms: %u after at least one save (at most %u saves), %u with a temporary file "
           "left, of which the next start offered %u as recovery files, left %u that no record named and removed the "
           "others, %u with a recovery file of a rewrite left, %u of those with the file damaged\n",
           is_rewrite_in_place ? "rewrite in place" : "replace", round_count, delay_limit_milliseconds, saved_round_count,
           highest_content_index, temporary_round_count, offered_round_count, unrecorded_round_count, recovery_round_count,
           damaged_round_count);
    // The rounds are worth something only when the signal came while the program was saving.
    if (round_count >= 20) CHECK(saved_round_count > 0);
}

int main(int argument_count, char **arguments) {
    test_files_begin(&files, 256ull << 20);
    work_directory = test_path(&files, "work");
    home_directory = test_path(&files, "home");
    CHECK(mkdir(test_c_string(work_directory), 0755) == 0 && mkdir(test_c_string(home_directory), 0755) == 0);
    file_path = path_join(work_directory, string_literal("file.txt"), &files.arena);
    second_name_path = path_join(work_directory, string_literal("second-name.txt"), &files.arena);

    // The program lies beside the test: <build directory>/cx.app/Contents/MacOS/cx.
    char own_path[PATH_MAX];
    uint32_t own_path_size = sizeof(own_path);
    CHECK(_NSGetExecutablePath(own_path, &own_path_size) == 0);
    program_path =
        path_join(path_directory(string_from_c_string(own_path)), string_literal("cx.app/Contents/MacOS/cx"), &files.arena);
    CHECK(test_path_exists(program_path));
    create_contents();

    // With arguments: <seed> <rounds of each kind> <longest delay in milliseconds>.
    uint64_t seed = argument_count > 1 ? strtoull(arguments[1], nullptr, 10) : 20261221;
    uint32_t round_count =
        argument_count > 2 ? (uint32_t)strtoul(arguments[2], nullptr, 10) : (memory_is_guarded() ? 4 : 24);
    uint32_t delay_limit = argument_count > 3 ? (uint32_t)strtoul(arguments[3], nullptr, 10) : 700;
    if (test_failure_count == 0) {
        run_rounds(seed, round_count, delay_limit, false);
        run_rounds(seed + 1, round_count, delay_limit, true);
    }

    test_files_end(&files);
    return test_finish("app_core_saving_kill");
}
