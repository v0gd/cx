#pragma once

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include "base/string.h"
#include "test.h"

// What the tests of the git index and of the ignore rules share: a directory for fixtures and the
// git program as their oracle, run with a neutral environment so that neither the user's
// configuration nor the repository around the build directory can change what it prints.
//
// Every path a test creates, changes or removes, and every directory git is run in, is checked
// with git_fixture_contains_path, and the test stops when the path does not lie inside the
// fixture's directory: a mistake in a test must not reach any other file.

struct GitFixture {
    Arena arena;        // the paths below, and each command while it runs
    String root_path;   // from test_directory_create; removed by git_fixture_destroy
    String home_path;   // an empty directory that git is given as HOME
};

inline bool git_fixture_contains_path(const GitFixture *fixture, String path) {
    bool is_inside = path.size > fixture->root_path.size + 1 && string_starts_with(path, fixture->root_path) &&
                     path.data[fixture->root_path.size] == '/' && memchr(path.data, 0, path.size) == nullptr;
    for (uint64_t offset = fixture->root_path.size; is_inside && offset < path.size; offset += 1) {
        if (path.data[offset] != '/') continue;
        uint64_t name_end_offset = string_find_byte(path, '/', offset + 1);
        if (string_equals(string_slice(path, offset + 1, name_end_offset), string_literal(".."))) is_inside = false;
    }
    return is_inside;
}

inline const char *git_fixture_c_path(const GitFixture *fixture, String path, Arena *arena) {
    ASSERT(git_fixture_contains_path(fixture, path));
    const char *c_path = string_to_c_string(path, arena);
    ASSERT(c_path != nullptr);
    return c_path;
}

inline void git_fixture_write_file(const GitFixture *fixture, String path, String content) {
    ASSERT(git_fixture_contains_path(fixture, path));
    CHECK(test_file_write(path, content));
}

// Creates the directory `relative_path` below `base_path`, and its missing parents below `base_path`.
// With an empty `relative_path` it creates `base_path` itself.
inline void git_fixture_create_directories(const GitFixture *fixture, String base_path, String relative_path, Arena *arena) {
    if (relative_path.size == 0) {
        mkdir(git_fixture_c_path(fixture, base_path, arena), 0755);
        return;
    }
    for (uint64_t offset = 1; offset <= relative_path.size; offset += 1) {
        if (offset < relative_path.size && relative_path.data[offset] != '/') continue;
        String path = path_join(base_path, string_slice(relative_path, 0, offset), arena);
        mkdir(git_fixture_c_path(fixture, path, arena), 0755);
    }
}

inline GitFixture git_fixture_create() {
    GitFixture fixture = {};
    fixture.arena = arena_create(64 << 20);
    fixture.root_path = test_directory_create(&fixture.arena);
    fixture.home_path = path_join(fixture.root_path, string_literal("home"), &fixture.arena);
    CHECK(mkdir(git_fixture_c_path(&fixture, fixture.home_path, &fixture.arena), 0755) == 0);
    return fixture;
}

inline void git_fixture_destroy(GitFixture *fixture) {
    test_directory_remove(fixture->root_path);
    arena_destroy(&fixture->arena);
    *fixture = {};
}

// Appends `text` as one word of a /bin/sh command.
inline void shell_append_quoted(StringBuilder *builder, String text) {
    string_builder_append_byte(builder, '\'');
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        if (text.data[offset] == '\'') {
            string_builder_append(builder, string_literal("'\\''"));
        } else {
            string_builder_append_byte(builder, text.data[offset]);
        }
    }
    string_builder_append_byte(builder, '\'');
}

// Runs git in `directory_path`, which is the fixture's directory or lies inside it. `arguments` is shell text
// that follows the program: quoted words and redirections. The standard output goes to `output` as
// with test_command_run; errors are discarded. `arena` is not the fixture's own, which is rewound here.
//
// The environment holds nothing of the user's: no configuration outside the repository is read, and
// identity and dates are fixed so that the objects a fixture creates are the same in every run.
inline int32_t git_fixture_run(GitFixture *fixture, String directory_path, String arguments, Arena *arena,
                               uint64_t output_capacity, String *output) {
    uint64_t used_size_before = fixture->arena.used_size;
    ASSERT(string_equals(directory_path, fixture->root_path) || git_fixture_contains_path(fixture, directory_path));
    StringBuilder command = string_builder_create(arguments.size + 16384, &fixture->arena);
    string_builder_append(&command, string_literal("cd "));
    shell_append_quoted(&command, directory_path);
    // A git that does not come to an end is stopped by the limit on its processor time, and the run fails.
    string_builder_append(&command, string_literal(" && ulimit -t 100 && exec env -i PATH=/usr/bin:/bin HOME="));
    shell_append_quoted(&command, fixture->home_path);
    string_builder_append(&command, string_literal(" XDG_CONFIG_HOME="));
    shell_append_quoted(&command, fixture->home_path);
    string_builder_append(&command, string_literal(" GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 GIT_ATTR_NOSYSTEM=1"
                                                   " GIT_CEILING_DIRECTORIES=\"$GIT_CEILING_DIRECTORIES\""
                                                   " GIT_CONFIG_COUNT=2 GIT_CONFIG_KEY_0=gc.auto GIT_CONFIG_VALUE_0=0"
                                                   " GIT_CONFIG_KEY_1=maintenance.auto GIT_CONFIG_VALUE_1=false"
                                                   " GIT_TERMINAL_PROMPT=0 LC_ALL=C TZ=UTC"
                                                   " GIT_AUTHOR_NAME=cx GIT_AUTHOR_EMAIL=cx@example.com"
                                                   " GIT_AUTHOR_DATE=2020-01-01T00:00:00Z"
                                                   " GIT_COMMITTER_NAME=cx GIT_COMMITTER_EMAIL=cx@example.com"
                                                   " GIT_COMMITTER_DATE=2020-01-01T00:00:00Z git "));
    string_builder_append(&command, arguments);
    string_builder_append(&command, string_literal(" 2>/dev/null"));
    ASSERT(!command.is_truncated);
    int32_t status = test_command_run(string_builder_string(&command), arena, output_capacity, output);
    arena_rewind(&fixture->arena, used_size_before);
    return status;
}

// What no file does on request: a read() that is interrupted, fails, returns less than was asked
// for, or finds the file shorter than fstat() said. The read() below takes the place of the system's
// for everything linked into the test executable, because a definition in the executable is found
// before the one in a system library; it is not inline, or it would be left out of an executable
// that does not call it itself. While test_read_faults is zero-filled it changes nothing.
struct TestReadFaults {
    uint64_t size_limit;          // every call reads at most this many bytes; 0 for no limit
    uint32_t call_count;          // calls since the struct was set
    uint32_t fault_call_index;    // the call that the faults below hit, in this order
    uint32_t interrupt_count;     // it fails this many times with EINTR
    bool should_fail;             // then it fails with EIO
    const char *cut_path;   // or this file is cut to cut_size before it reads; null for none
    uint64_t cut_size;
};

inline TestReadFaults test_read_faults;

extern "C" ssize_t read(int descriptor, void *buffer, size_t size) {
    TestReadFaults *faults = &test_read_faults;
    if (faults->call_count == faults->fault_call_index) {
        if (faults->interrupt_count > 0) {
            faults->interrupt_count -= 1;
            errno = EINTR;
            return -1;
        }
        if (faults->should_fail) {
            errno = EIO;
            return -1;
        }
        if (faults->cut_path != nullptr) CHECK(truncate(faults->cut_path, (off_t)faults->cut_size) == 0);
    }
    faults->call_count += 1;
    if (faults->size_limit != 0 && size > faults->size_limit) size = (size_t)faults->size_limit;
    struct iovec part = {buffer, size};
    return readv(descriptor, &part, 1);
}

// The next calls of open() from the test executable fail this many times with EINTR; the open()
// below takes the place of the system's in the same way.
inline uint32_t test_open_interrupt_count;

extern "C" int open(const char *path, int flags, ...) {
    if (test_open_interrupt_count > 0) {
        test_open_interrupt_count -= 1;
        errno = EINTR;
        return -1;
    }
    va_list arguments;
    va_start(arguments, flags);
    int mode = (flags & O_CREAT) != 0 ? va_arg(arguments, int) : 0;
    va_end(arguments);
    return openat(AT_FDCWD, path, flags, mode);
}

// Prints bytes so that a failure report shows every one of them: anything outside printable ASCII as \xNN.
inline void test_print_bytes(String text) {
    for (uint64_t offset = 0; offset < text.size; offset += 1) {
        uint8_t byte = text.data[offset];
        if (byte >= 0x20 && byte < 0x7f && byte != '\\') {
            fputc(byte, stderr);
        } else {
            fprintf(stderr, "\\x%02X", byte);
        }
    }
}
