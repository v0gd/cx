#include "test.h"

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fts.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "base/string.h"

uint64_t test_check_count = 0;
uint64_t test_failure_count = 0;

constexpr uint64_t TEST_REPORTED_FAILURE_LIMIT = 50;

void test_report_failure(const char *expression, const char *file, int32_t line) {
    test_failure_count += 1;
    if (test_failure_count <= TEST_REPORTED_FAILURE_LIMIT) {
        fprintf(stderr, "%s:%d: CHECK failed: %s\n", file, line, expression);
    }
}

int32_t test_finish(const char *suite_name) {
    printf("%s: %llu checks, %llu failed\n", suite_name, (unsigned long long)test_check_count,
           (unsigned long long)test_failure_count);
    return test_failure_count == 0 ? 0 : 1;
}

String test_directory_create(Arena *arena) {
    const char *parent = getenv("TMPDIR");
    if (parent == nullptr || parent[0] == 0) parent = "/tmp";
    String parent_path = string_from_c_string(parent);
    while (parent_path.size > 1 && parent_path.data[parent_path.size - 1] == '/') parent_path.size -= 1;
    String pattern = path_join(parent_path, string_literal("cx-test-XXXXXX"), arena);
    ASSERT(pattern.data != nullptr);
    char *created = mkdtemp((char *)pattern.data);
    ASSERT(created != nullptr);
    // Tests compare paths with what the code under test resolves, so hand out the resolved form.
    char resolved[PATH_MAX];
    ASSERT(realpath(created, resolved) != nullptr);
    return string_copy(string_from_c_string(resolved), arena);
}

void test_directory_remove(String path) {
    Arena arena = arena_create(1 << 16);
    char *paths[2] = {(char *)string_to_c_string(path, &arena), nullptr};
    FTS *tree = fts_open(paths, FTS_PHYSICAL | FTS_NOSTAT, nullptr);
    if (tree != nullptr) {
        for (FTSENT *entry = fts_read(tree); entry != nullptr; entry = fts_read(tree)) {
            // Directories must be writable and searchable to be emptied, whatever a test did to them.
            if (entry->fts_info == FTS_D) chmod(entry->fts_accpath, 0700);
            if (entry->fts_info == FTS_DP) {
                rmdir(entry->fts_accpath);
            } else if (entry->fts_info != FTS_D) {
                unlink(entry->fts_accpath);
            }
        }
        fts_close(tree);
    }
    arena_destroy(&arena);
}

bool test_file_write(String path, String content) {
    Arena arena = arena_create(1 << 16);
    int descriptor = open(string_to_c_string(path, &arena), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    arena_destroy(&arena);
    if (descriptor < 0) return false;
    uint64_t written_size = 0;
    while (written_size < content.size) {
        ssize_t result = write(descriptor, content.data + written_size, content.size - written_size);
        if (result <= 0) break;
        written_size += (uint64_t)result;
    }
    close(descriptor);
    return written_size == content.size;
}

void test_file_read(String path, Arena *arena, String *content) {
    *content = {};
    Arena path_arena = arena_create(1 << 16);
    int descriptor = open(string_to_c_string(path, &path_arena), O_RDONLY);
    arena_destroy(&path_arena);
    if (descriptor < 0) return;
    struct stat status;
    if (fstat(descriptor, &status) == 0) {
        uint64_t size = (uint64_t)status.st_size;
        uint8_t *data = arena_allocate(arena, size + 1, 1);
        uint64_t read_size = 0;
        while (data != nullptr && read_size < size) {
            ssize_t result = read(descriptor, data + read_size, size - read_size);
            if (result <= 0) break;
            read_size += (uint64_t)result;
        }
        if (data != nullptr && read_size == size) *content = {data, size};
    }
    close(descriptor);
}

int32_t test_command_run(String command, Arena *arena, uint64_t output_capacity, String *output) {
    if (output != nullptr) *output = {};
    // Guard Malloc is already loaded into this process; children must not load it.
    unsetenv("DYLD_INSERT_LIBRARIES");
    Arena command_arena = arena_create(command.size + (1 << 16));
    FILE *pipe = popen(string_to_c_string(command, &command_arena), "r");
    arena_destroy(&command_arena);
    if (pipe == nullptr) return -1;
    uint8_t *data = output_capacity > 0 ? arena_allocate(arena, output_capacity, 1) : nullptr;
    uint64_t size = 0;
    uint8_t discarded[4096];
    for (;;) {
        uint8_t *target = size < output_capacity && data != nullptr ? data + size : discarded;
        uint64_t room = target == discarded ? sizeof(discarded) : output_capacity - size;
        size_t read_size = fread(target, 1, room, pipe);
        if (read_size == 0) break;
        if (target != discarded) size += read_size;
    }
    int status = pclose(pipe);
    if (output != nullptr && data != nullptr) *output = {data, size};
    if (status == -1 || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}
