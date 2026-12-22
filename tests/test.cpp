#include "test.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fts.h>
#include <limits.h>
#include <mach/mach.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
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

// Every path that test_directory_create returned in this process, whether the directory still
// exists or not: a test may remove its directory and make it again.
constexpr uint32_t TEST_DIRECTORY_LIMIT = 4096;
constexpr uint64_t TEST_DIRECTORY_PATH_CAPACITY = 256;
static char test_directory_paths[TEST_DIRECTORY_LIMIT][TEST_DIRECTORY_PATH_CAPACITY];
static uint32_t test_directory_count;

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
    ASSERT(test_directory_count < TEST_DIRECTORY_LIMIT && strlen(resolved) < TEST_DIRECTORY_PATH_CAPACITY);
    memcpy(test_directory_paths[test_directory_count], resolved, strlen(resolved) + 1);
    test_directory_count += 1;
    // The git program looks for a repository in the directories above the one it runs in. Stopped
    // below the directory that holds the test directories, and at that directory itself, it finds
    // none when a fixture has none, whatever repository $TMPDIR lies in.
    char ceilings[2 * PATH_MAX + 2];
    uint64_t parent_size = strlen(resolved);
    while (parent_size > 1 && resolved[parent_size - 1] != '/') parent_size -= 1;
    if (parent_size > 1) parent_size -= 1;
    uint64_t grandparent_size = parent_size;
    while (grandparent_size > 1 && resolved[grandparent_size - 1] != '/') grandparent_size -= 1;
    if (grandparent_size > 1) grandparent_size -= 1;
    snprintf(ceilings, sizeof(ceilings), "%.*s:%.*s", (int)parent_size, resolved, (int)grandparent_size, resolved);
    setenv("GIT_CEILING_DIRECTORIES", ceilings, 1);
    // After a commit of thousands of objects the git program packs the repository in a process
    // of its own, which goes on when the test has removed its directory and writes into it again.
    setenv("GIT_CONFIG_COUNT", "2", 1);
    setenv("GIT_CONFIG_KEY_0", "gc.auto", 1);
    setenv("GIT_CONFIG_VALUE_0", "0", 1);
    setenv("GIT_CONFIG_KEY_1", "maintenance.auto", 1);
    setenv("GIT_CONFIG_VALUE_1", "false", 1);
    return string_copy(string_from_c_string(resolved), arena);
}

String test_user_directory_create(Arena *arena) {
    String user_directory = test_directory_create(arena);
    Arena path_arena = arena_create(1 << 16);
    const char *path = string_to_c_string(user_directory, &path_arena);
    String configuration_home = path_join(user_directory, string_literal("xdg"), &path_arena);
    ASSERT(path != nullptr && configuration_home.data != nullptr);
    setenv("CX_USER_DIRECTORY", path, 1);
    setenv("HOME", path, 1);
    setenv("XDG_CONFIG_HOME", string_to_c_string(configuration_home, &path_arena), 1);
    setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
    setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
    arena_destroy(&path_arena);
    return user_directory;
}

// The index of the test directory that `resolved_path` names or lies in, or INVALID_INDEX;
// `is_itself` tells which of the two.
static uint32_t test_directory_index(const char *resolved_path, bool *is_itself) {
    uint64_t size = strlen(resolved_path);
    for (uint32_t index = 0; index < test_directory_count; index += 1) {
        uint64_t directory_size = strlen(test_directory_paths[index]);
        if (size < directory_size) continue;
        if (memcmp(resolved_path, test_directory_paths[index], directory_size) != 0) continue;
        if (size > directory_size && resolved_path[directory_size] != '/') continue;
        *is_itself = size == directory_size;
        return index;
    }
    return INVALID_INDEX;
}

// The index of the test directory that `path` names or whose entry it names, or INVALID_INDEX.
static uint32_t test_directory_index_of_path(String path, bool *is_itself) {
    *is_itself = false;
    while (path.size > 1 && path.data[path.size - 1] == '/') path.size -= 1;
    uint64_t name_offset = path.size;
    while (name_offset > 0 && path.data[name_offset - 1] != '/') name_offset -= 1;
    if (path.size == 0 || path.size >= PATH_MAX) return INVALID_INDEX;
    String name = string_slice(path, name_offset, path.size);
    // A relative path starts at the working directory, which a test may have moved into its directory.
    char parent[PATH_MAX] = ".";
    if (name_offset > 0) {
        uint64_t parent_size = maximum<uint64_t>(name_offset - 1, 1);
        memcpy(parent, path.data, parent_size);
        parent[parent_size] = 0;
    }
    char resolved[PATH_MAX];
    if (string_equals(name, string_literal("..")) || string_equals(name, string_literal("."))) {
        // Such a name is no entry of its own: the directory it stands for is asked for.
        memcpy(parent, path.data, path.size);
        parent[path.size] = 0;
        if (realpath(parent, resolved) == nullptr) return INVALID_INDEX;
        return test_directory_index(resolved, is_itself);
    }
    if (realpath(parent, resolved) == nullptr) return INVALID_INDEX;
    bool is_parent_itself = false;
    uint32_t index = test_directory_index(resolved, &is_parent_itself);
    if (index != INVALID_INDEX) return index;
    // The parent is outside: then the path can only be a test directory itself.
    uint64_t resolved_size = strlen(resolved);
    if (resolved_size + 1 + name.size >= PATH_MAX) return INVALID_INDEX;
    resolved[resolved_size] = '/';
    memcpy(resolved + resolved_size + 1, name.data, name.size);
    resolved[resolved_size + 1 + name.size] = 0;
    index = test_directory_index(resolved, is_itself);
    return index != INVALID_INDEX && *is_itself ? index : INVALID_INDEX;
}

bool test_path_is_inside_test_directory(String path) {
    bool is_itself = false;
    return test_directory_index_of_path(path, &is_itself) != INVALID_INDEX;
}

static void test_report_path_outside(const char *helper, String path) {
    fprintf(stderr, "%s: \"%.*s\" is not inside a test directory of this test: nothing is done\n", helper,
            (int)minimum<uint64_t>(path.size, 1024), (const char *)path.data);
}

// Where `target`, the text of a symbolic link in the directory `directory` (a path without links),
// leads: links on the way are followed, and names that do not exist are appended as they are.
// False when the path does not fit or the links are nested too deeply.
static bool test_link_target_resolve(const char *directory, const char *target, uint32_t depth, char *resolved) {
    char current[PATH_MAX];
    if (strlen(directory) >= PATH_MAX) return false;
    memcpy(current, target[0] == '/' ? "/" : directory, target[0] == '/' ? 2 : strlen(directory) + 1);
    const char *name = target;
    while (*name != 0) {
        while (*name == '/') name += 1;
        uint64_t name_size = 0;
        while (name[name_size] != 0 && name[name_size] != '/') name_size += 1;
        uint64_t current_size = strlen(current);
        if (name_size == 2 && name[0] == '.' && name[1] == '.') {
            while (current_size > 1 && current[current_size - 1] != '/') current_size -= 1;
            if (current_size > 1) current_size -= 1;
            current[current_size] = 0;
        } else if (name_size > 0 && !(name_size == 1 && name[0] == '.')) {
            char next[PATH_MAX];
            if (current_size + 1 + name_size >= PATH_MAX) return false;
            int32_t next_size =
                snprintf(next, sizeof(next), "%s/%.*s", current_size == 1 ? "" : current, (int)name_size, name);
            struct stat status;
            char next_target[PATH_MAX];
            ssize_t next_target_size = -1;
            if (lstat(next, &status) == 0 && S_ISLNK(status.st_mode)) {
                next_target_size = readlink(next, next_target, sizeof(next_target) - 1);
            }
            if (next_target_size >= 0) {
                if (depth >= 16) return false;
                next_target[next_target_size] = 0;
                char followed[PATH_MAX];
                if (!test_link_target_resolve(current, next_target, depth + 1, followed)) return false;
                memcpy(current, followed, strlen(followed) + 1);
            } else {
                memcpy(current, next, (uint64_t)next_size + 1);
            }
        }
        name += name_size;
    }
    memcpy(resolved, current, strlen(current) + 1);
    return true;
}

bool test_path_resolves_inside_test_directory(String path) {
    if (path.size == 0 || path.size >= PATH_MAX) return false;
    char given[PATH_MAX];
    memcpy(given, path.data, path.size);
    given[path.size] = 0;
    char resolved[PATH_MAX];
    if (realpath(given, resolved) == nullptr) return false;
    bool is_itself = false;
    return test_directory_index(resolved, &is_itself) != INVALID_INDEX;
}

bool test_directory_links_stay_inside(String directory) {
    char root[PATH_MAX];
    bool is_itself = false;
    Arena arena = arena_create(1 << 16);
    bool is_inside = realpath(string_to_c_string(directory, &arena), root) != nullptr &&
                     test_directory_index(root, &is_itself) != INVALID_INDEX;
    arena_destroy(&arena);
    if (!is_inside) {
        test_report_path_outside("test_directory_links_stay_inside", directory);
        return false;
    }
    char *paths[2] = {root, nullptr};
    FTS *tree = fts_open(paths, FTS_PHYSICAL | FTS_NOSTAT, nullptr);
    if (tree == nullptr) return false;
    bool is_staying = true;
    for (FTSENT *entry = fts_read(tree); entry != nullptr && is_staying; entry = fts_read(tree)) {
        char target[PATH_MAX];
        ssize_t target_size = entry->fts_info == FTS_D || entry->fts_info == FTS_DP
                                  ? -1
                                  : readlink(entry->fts_accpath, target, sizeof(target) - 1);
        if (target_size < 0) continue;
        target[target_size] = 0;
        char link_directory[PATH_MAX];
        uint64_t directory_size = entry->fts_pathlen - entry->fts_namelen;
        memcpy(link_directory, entry->fts_path, directory_size);
        link_directory[directory_size > 1 ? directory_size - 1 : directory_size] = 0;
        char resolved[PATH_MAX];
        // Links that have no end, as a loop of them, lead nowhere and so not out.
        bool is_resolved = test_link_target_resolve(link_directory, target, 0, resolved);
        is_staying = !is_resolved || test_directory_index(resolved, &is_itself) != INVALID_INDEX;
        if (!is_staying)
            fprintf(stderr, "the symbolic link \"%s\" to \"%s\" leads out of the test directories\n", entry->fts_path,
                    target);
    }
    fts_close(tree);
    return is_staying;
}

void test_directory_remove(String path) {
    bool is_test_directory = false;
    if (test_directory_index_of_path(path, &is_test_directory) == INVALID_INDEX) {
        test_report_path_outside("test_directory_remove", path);
        return;
    }
    if (is_test_directory) CHECK(test_directory_links_stay_inside(path));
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
    if (!test_path_is_inside_test_directory(path)) {
        test_report_path_outside("test_file_write", path);
        return false;
    }
    Arena arena = arena_create(1 << 16);
    int descriptor = open(string_to_c_string(path, &arena), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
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

bool test_file_write_through_link(String path, String content) {
    constexpr uint32_t LINK_COUNT_LIMIT = 8;
    Arena arena = arena_create(1 << 20);
    String current_path = path;
    bool is_written = false;
    for (uint32_t link_count = 0; link_count <= LINK_COUNT_LIMIT; link_count += 1) {
        if (!test_path_is_inside_test_directory(current_path)) {
            test_report_path_outside("test_file_write_through_link", current_path);
            break;
        }
        char target[PATH_MAX];
        ssize_t target_size = readlink(string_to_c_string(current_path, &arena), target, sizeof(target) - 1);
        if (target_size < 0) {
            is_written = test_file_write(current_path, content);
            break;
        }
        if (target_size == 0) break;
        String target_path = {(const uint8_t *)target, (uint64_t)target_size};
        if (target[0] != '/') {
            uint64_t name_offset = current_path.size;
            while (name_offset > 0 && current_path.data[name_offset - 1] != '/') name_offset -= 1;
            target_path = path_join(string_slice(current_path, 0, name_offset), target_path, &arena);
        }
        current_path = string_copy(target_path, &arena);
        if (current_path.data == nullptr) break;
    }
    arena_destroy(&arena);
    return is_written;
}

uint64_t test_thread_time_nanoseconds() {
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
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

uint64_t test_thread_time_nanoseconds_of(pthread_t thread) {
    thread_basic_info_data_t info = {};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(thread), THREAD_BASIC_INFO, (thread_info_t)&info, &count) != KERN_SUCCESS)
        return 0;
    uint64_t seconds = (uint64_t)info.user_time.seconds + (uint64_t)info.system_time.seconds;
    uint64_t microseconds = (uint64_t)info.user_time.microseconds + (uint64_t)info.system_time.microseconds;
    return seconds * 1000000000 + microseconds * 1000;
}

TestTimes test_times_now() {
    return {time_now_nanoseconds(), test_thread_time_nanoseconds()};
}

TestTimes test_times_since(TestTimes start) {
    TestTimes now = test_times_now();
    return {now.clock_nanoseconds - start.clock_nanoseconds, now.thread_nanoseconds - start.thread_nanoseconds};
}
