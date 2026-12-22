#pragma once

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>

#include "base/string.h"
#include "git/git_objects.h"
#include "git/git_repository.h"
#include "test.h"

// What the tests of src/git share: fixture repositories made by the git program below a directory
// of test_directory_create, and the answers of the git program as the oracle. The git program sees
// no configuration of the user or the system, and neither does the reader under test.

constexpr uint64_t TEST_GIT_COMMAND_SIZE_LIMIT = 16384;
constexpr uint64_t TEST_GIT_OUTPUT_CAPACITY = 1 << 20;

// Points HOME and XDG_CONFIG_HOME of this process, and so of every command it runs, into
// `home_path`, and fixes the identity and the dates of the commits the git program makes.
inline void test_git_environment_set(String home_path) {
    Arena arena = arena_create(1 << 16);
    const char *home = string_to_c_string(home_path, &arena);
    String configuration_home = path_join(home_path, string_literal("xdg"), &arena);
    setenv("HOME", home, 1);
    setenv("XDG_CONFIG_HOME", (const char *)configuration_home.data, 1);
    setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
    setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
    setenv("GIT_AUTHOR_NAME", "Test Author", 1);
    setenv("GIT_AUTHOR_EMAIL", "author@example.com", 1);
    setenv("GIT_COMMITTER_NAME", "Test Committer", 1);
    setenv("GIT_COMMITTER_EMAIL", "committer@example.com", 1);
    setenv("GIT_AUTHOR_DATE", "1700000000 +0000", 1);
    setenv("GIT_COMMITTER_DATE", "1700000000 +0000", 1);
    setenv("GIT_TERMINAL_PROMPT", "0", 1);
    setenv("TZ", "UTC", 1);
    unsetenv("GIT_DIR");
    unsetenv("GIT_WORK_TREE");
    unsetenv("GIT_INDEX_FILE");
    unsetenv("GIT_OBJECT_DIRECTORY");
    unsetenv("GIT_ALTERNATE_OBJECT_DIRECTORIES");
    arena_destroy(&arena);
}

// Runs a shell command in `directory`, which must be a test directory or lie inside one. Its
// standard output, up to `output_capacity` bytes, is returned in `arena`. Returns the exit status,
// or -1 when the command was not run.
inline int32_t test_git_command_run(Arena *arena, String directory, String command, uint64_t output_capacity,
                                    String *output) {
    if (output != nullptr) *output = {};
    if (!test_path_is_inside_test_directory(directory)) {
        fprintf(stderr, "test_git_command_run: \"%.*s\" is not inside a test directory: the command is not run\n",
                (int)minimum<uint64_t>(directory.size, 1024), (const char *)directory.data);
        return -1;
    }
    Arena command_arena = arena_create(TEST_GIT_COMMAND_SIZE_LIMIT + directory.size + 64);
    StringBuilder builder = string_builder_create(TEST_GIT_COMMAND_SIZE_LIMIT + directory.size + 32, &command_arena);
    string_builder_append(&builder, string_literal("cd '"));
    string_builder_append(&builder, directory);
    string_builder_append(&builder, string_literal("' && { "));
    string_builder_append(&builder, command);
    string_builder_append(&builder, string_literal(" ; } 2>/dev/null"));
    ASSERT(!builder.is_truncated);
    String text = {};
    int32_t status = test_command_run(string_builder_string(&builder), arena, output_capacity, &text);
    if (output != nullptr) *output = text;
    arena_destroy(&command_arena);
    return status;
}

// Runs a command that must succeed and returns its output without trailing newlines; a failure is
// reported with the command.
__attribute__((format(printf, 3, 4))) inline String test_git_run(Arena *arena, String directory, const char *format, ...) {
    char command[TEST_GIT_COMMAND_SIZE_LIMIT];
    va_list arguments;
    va_start(arguments, format);
    int32_t size = vsnprintf(command, sizeof(command), format, arguments);
    va_end(arguments);
    ASSERT(size >= 0 && (uint64_t)size < sizeof(command));
    String output = {};
    int32_t status =
        test_git_command_run(arena, directory, string_from_c_string(command), TEST_GIT_OUTPUT_CAPACITY, &output);
    test_check_count += 1;
    if (status != 0) {
        fprintf(stderr, "command failed with status %d: %s\n", status, command);
        test_report_failure("fixture command", __FILE__, __LINE__);
    }
    while (output.size > 0 && output.data[output.size - 1] == '\n') output.size -= 1;
    return output;
}

// The exit status of a command that may fail.
__attribute__((format(printf, 3, 4))) inline int32_t test_git_status(Arena *arena, String directory, const char *format,
                                                                     ...) {
    char command[TEST_GIT_COMMAND_SIZE_LIMIT];
    va_list arguments;
    va_start(arguments, format);
    int32_t size = vsnprintf(command, sizeof(command), format, arguments);
    va_end(arguments);
    ASSERT(size >= 0 && (uint64_t)size < sizeof(command));
    return test_git_command_run(arena, directory, string_from_c_string(command), 0, nullptr);
}

inline String test_git_path(Arena *arena, String directory, const char *name) {
    String path = path_join(directory, string_from_c_string(name), arena);
    ASSERT(path.data != nullptr);
    return path;
}

inline GitObjectId test_git_id(String digits, uint32_t object_id_size) {
    GitObjectId id = {};
    bool is_parsed = git_object_id_parse(digits, object_id_size, &id);
    test_check_count += 1;
    if (!is_parsed) {
        fprintf(stderr, "not an object id: %.*s\n", (int)minimum<uint64_t>(digits.size, 80), (const char *)digits.data);
        test_report_failure("oracle object id", __FILE__, __LINE__);
    }
    return id;
}

// What `git rev-parse <revision>` prints, as an object id.
inline GitObjectId test_git_rev_parse(Arena *arena, String directory, uint32_t object_id_size, const char *revision) {
    return test_git_id(test_git_run(arena, directory, "git rev-parse '%s'", revision), object_id_size);
}

inline GitObjectKind test_git_kind(String name) {
    if (string_equals(name, string_literal("commit"))) return GitObjectKind::Commit;
    if (string_equals(name, string_literal("tree"))) return GitObjectKind::Tree;
    if (string_equals(name, string_literal("blob"))) return GitObjectKind::Blob;
    if (string_equals(name, string_literal("tag"))) return GitObjectKind::Tag;
    return GitObjectKind::None;
}

struct TestGitObject {
    GitObjectId id;
    GitObjectKind kind;
    String content;
};

// Every object the git program finds in a repository, with its content, ascending by object id:
// what `git cat-file --batch --batch-all-objects` prints.
inline void test_git_objects_read(Arena *arena, String directory, uint32_t object_id_size, TestGitObject **objects,
                                  uint32_t *object_count) {
    *objects = nullptr;
    *object_count = 0;
    String sizes = test_git_run(
        arena, directory,
        "git cat-file --batch-check='%%(objectsize)' --batch-all-objects | awk '{ s += $1 + 128 } END { print s + 0, NR }'");
    uint64_t space_offset = string_find_byte(sizes, ' ', 0);
    uint64_t capacity = 0;
    uint64_t count = 0;
    bool is_parsed = space_offset != INVALID_OFFSET &&
                     string_parse_uint64(string_slice(sizes, 0, space_offset), &capacity) &&
                     string_parse_uint64(string_slice(sizes, space_offset + 1, sizes.size), &count);
    CHECK(is_parsed);
    if (!is_parsed || count == 0) return;

    String text = {};
    int32_t status = test_git_command_run(arena, directory, string_literal("git cat-file --batch --batch-all-objects"),
                                          capacity + 1, &text);
    CHECK(status == 0);
    TestGitObject *items = arena_allocate_array<TestGitObject>(arena, count);
    ASSERT(items != nullptr);
    uint64_t offset = 0;
    uint32_t parsed_count = 0;
    uint64_t digit_count = 2 * (uint64_t)object_id_size;
    while (parsed_count < count) {
        uint64_t line_end_offset = string_find_byte(text, '\n', offset);
        if (line_end_offset == INVALID_OFFSET) break;
        String line = string_slice(text, offset, line_end_offset);
        uint64_t kind_end_offset = string_find_byte(line, ' ', digit_count + 1);
        uint64_t size = 0;
        if (line.size < digit_count + 4 || kind_end_offset == INVALID_OFFSET ||
            !string_parse_uint64(string_slice(line, kind_end_offset + 1, line.size), &size)) {
            break;
        }
        TestGitObject *object = &items[parsed_count];
        object->id = test_git_id(string_slice(line, 0, digit_count), object_id_size);
        object->kind = test_git_kind(string_slice(line, digit_count + 1, kind_end_offset));
        if (size > text.size - minimum(text.size, line_end_offset + 1)) break;
        object->content = string_slice(text, line_end_offset + 1, line_end_offset + 1 + size);
        offset = line_end_offset + 1 + size + 1;
        parsed_count += 1;
    }
    CHECK(parsed_count == count);
    *objects = items;
    *object_count = parsed_count;
}

inline void test_git_print_rate(const char *label, uint64_t count, uint64_t elapsed_nanoseconds) {
    double seconds = (double)elapsed_nanoseconds / 1e9;
    printf("  %-58s %10.3f ms  %12.0f per second\n", label, seconds * 1e3, seconds > 0 ? (double)count / seconds : 0.0);
}

inline void test_git_print_time(const char *label, uint64_t elapsed_nanoseconds) {
    printf("  %-58s %10.3f ms\n", label, (double)elapsed_nanoseconds / 1e6);
}

// `full_count` in the plain run of the optimized build, where measurements are taken; elsewhere
// `reduced_count`, which keeps the debug build and the guarded runs short.
inline uint64_t test_git_scale(uint64_t full_count, uint64_t reduced_count) {
#ifdef NDEBUG
    bool is_optimized = true;
#else
    bool is_optimized = false;
#endif
    return is_optimized && !memory_is_guarded() ? full_count : reduced_count;
}

constexpr uint32_t TEST_DAMAGE_KIND_COUNT = 6;

// A damaged copy of `content` in `arena`: cut short, with bytes flipped, with a stretch overwritten
// by garbage or zeros, with garbage put in, or all garbage. `*label` names what was done.
inline String test_damage_apply(String content, uint64_t *random_state, Arena *arena, const char **label) {
    uint32_t kind = (uint32_t)(random_next(random_state) % TEST_DAMAGE_KIND_COUNT);
    uint64_t garbage_size = 1 + random_next(random_state) % 64;
    uint8_t *bytes = arena_allocate(arena, content.size + garbage_size, 1);
    ASSERT(bytes != nullptr);
    if (content.size > 0) memcpy(bytes, content.data, content.size);
    uint64_t position = content.size == 0 ? 0 : random_next(random_state) % content.size;
    if (kind == 0 || content.size == 0) {
        *label = "cut";
        return String{bytes, position};
    }
    if (kind == 1) {
        *label = "flipped bytes";
        uint64_t flip_count = 1 + random_next(random_state) % 4;
        for (uint64_t flip_index = 0; flip_index < flip_count; flip_index += 1) {
            bytes[random_next(random_state) % content.size] ^= (uint8_t)(1u << (random_next(random_state) % 8));
        }
        return String{bytes, content.size};
    }
    if (kind == 2 || kind == 3) {
        *label = kind == 2 ? "overwritten with garbage" : "overwritten with zeros";
        uint64_t size = minimum(garbage_size, content.size - position);
        for (uint64_t offset = 0; offset < size; offset += 1) {
            bytes[position + offset] = kind == 2 ? (uint8_t)random_next(random_state) : 0;
        }
        return String{bytes, content.size};
    }
    if (kind == 4) {
        *label = "garbage put in";
        memmove(bytes + position + garbage_size, bytes + position, content.size - position);
        for (uint64_t offset = 0; offset < garbage_size; offset += 1)
            bytes[position + offset] = (uint8_t)random_next(random_state);
        return String{bytes, content.size + garbage_size};
    }
    *label = "all garbage";
    uint64_t size = minimum(content.size, garbage_size * 8);
    for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = (uint8_t)random_next(random_state);
    return String{bytes, size};
}

// The number of descriptors this process holds open, among the first 4096.
inline uint32_t test_git_descriptor_count() {
    uint32_t count = 0;
    for (int32_t descriptor = 0; descriptor < 4096; descriptor += 1) {
        if (fcntl(descriptor, F_GETFD) != -1) count += 1;
    }
    return count;
}

// Called before the first test function and after every one: prints how long the function that just
// returned took, and checks that it left open no descriptor that was not open before the first.
inline void test_git_end_test(const char *test_name) {
    static uint64_t last_nanoseconds = 0;
    static uint32_t descriptor_count = 0;
    uint64_t now_nanoseconds = time_now_nanoseconds();
    if (last_nanoseconds == 0) {
        descriptor_count = test_git_descriptor_count();
    } else {
        printf("%-44s %8.0f ms\n", test_name, (double)(now_nanoseconds - last_nanoseconds) / 1e6);
        uint32_t count = test_git_descriptor_count();
        CHECK(count == descriptor_count);
        if (count != descriptor_count)
            printf("  %s left %d descriptors open\n", test_name, (int32_t)count - (int32_t)descriptor_count);
    }
    last_nanoseconds = time_now_nanoseconds();
}
