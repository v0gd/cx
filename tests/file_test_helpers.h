#pragma once

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "base/string.h"
#include "file/file.h"
#include "test.h"

// What the tests of src/file share. The oracle is the file system: files are made and read back
// here with plain system calls, never with the functions under test.

// The directories of one test. Paths made by these helpers end with a zero byte, so their data
// also works as a C string.
struct TestFiles {
    Arena arena;
    String directory;        // where the test keeps its files
    String user_directory;   // from test_user_directory_create: CX_USER_DIRECTORY and HOME for the code under test
};

static inline const char *test_c_string(String path) {
    return (const char *)path.data;
}

static inline void test_files_begin(TestFiles *files, uint64_t arena_size) {
    *files = {};
    files->arena = arena_create(arena_size);
    files->user_directory = test_user_directory_create(&files->arena);
    files->directory = test_directory_create(&files->arena);
}

static inline void test_files_end(TestFiles *files) {
    test_directory_remove(files->directory);
    test_directory_remove(files->user_directory);
    arena_destroy(&files->arena);
}

static inline String test_path(TestFiles *files, const char *name) {
    return path_join(files->directory, string_from_c_string(name), &files->arena);
}

static inline String test_user_path(TestFiles *files, const char *name) {
    return path_join(files->user_directory, string_from_c_string(name), &files->arena);
}

// The content of a file; data is null when it cannot be read.
static inline String test_file_bytes(TestFiles *files, String path) {
    String content;
    test_file_read(path, &files->arena, &content);
    return content;
}

// True when the file holds exactly `bytes`. Reads through a small buffer, so it also serves files
// that are too large for an arena.
static inline bool test_file_equals(String path, String bytes) {
    int32_t descriptor = open(test_c_string(path), O_RDONLY);
    if (descriptor < 0) return false;
    struct stat status;
    bool is_equal = fstat(descriptor, &status) == 0 && (uint64_t)status.st_size == bytes.size;
    constexpr uint64_t BUFFER_SIZE = 1ull << 20;
    uint8_t *buffer = memory_reserve(BUFFER_SIZE);
    uint64_t offset = 0;
    while (is_equal && offset < bytes.size) {
        ssize_t read_size = read(descriptor, buffer, minimum(BUFFER_SIZE, bytes.size - offset));
        if (read_size <= 0 || memcmp(buffer, bytes.data + offset, (uint64_t)read_size) != 0) {
            is_equal = false;
            break;
        }
        offset += (uint64_t)read_size;
    }
    memory_release(buffer, BUFFER_SIZE);
    close(descriptor);
    return is_equal;
}

static inline bool test_path_exists(String path) {
    struct stat status;
    return lstat(test_c_string(path), &status) == 0;
}

// The number of entries of a directory without "." and "..", or UINT32_MAX when it cannot be opened.
static inline uint32_t test_directory_entry_count(String path) {
    DIR *directory = opendir(test_c_string(path));
    if (directory == nullptr) return UINT32_MAX;
    uint32_t count = 0;
    for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) count += 1;
    }
    closedir(directory);
    return count;
}

// The number of entries whose name starts with `prefix`; the name of the last one found is copied
// into the arena.
static inline uint32_t test_directory_find(TestFiles *files, String path, const char *prefix, String *name) {
    *name = {};
    DIR *directory = opendir(test_c_string(path));
    if (directory == nullptr) return 0;
    uint32_t count = 0;
    for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
        if (strncmp(entry->d_name, prefix, strlen(prefix)) != 0) continue;
        count += 1;
        *name = string_copy(string_from_c_string(entry->d_name), &files->arena);
    }
    closedir(directory);
    return count;
}

// Removes every entry of a directory that holds files and symbolic links only. The directory may
// be reached through a symbolic link, but only one that stays inside the test directories:
// otherwise nothing is removed and the test fails.
static inline void test_directory_empty(String path) {
    struct stat status;
    if (lstat(test_c_string(path), &status) != 0) return;
    bool is_inside = test_path_resolves_inside_test_directory(path);
    // A link to nothing has no directory behind it to empty.
    if (!is_inside && stat(test_c_string(path), &status) != 0) return;
    CHECK(is_inside);
    if (!is_inside) return;
    for (;;) {
        DIR *directory = opendir(test_c_string(path));
        if (directory == nullptr) return;
        char name[NAME_MAX + 1] = {};
        for (struct dirent *entry = readdir(directory); entry != nullptr; entry = readdir(directory)) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            memcpy(name, entry->d_name, entry->d_namlen + 1u);
            break;
        }
        int32_t directory_descriptor = dirfd(directory);
        bool is_removed = name[0] != 0 && unlinkat(directory_descriptor, name, 0) == 0;
        closedir(directory);
        if (!is_removed) return;
    }
}

static inline FileIdentity test_identity(String path) {
    FileIdentity identity = {};
    struct stat status;
    if (stat(test_c_string(path), &status) != 0) return identity;
    identity.device = (uint64_t)(uint32_t)status.st_dev;
    identity.inode = status.st_ino;
    identity.size = (uint64_t)status.st_size;
    identity.modified_nanoseconds = (int64_t)status.st_mtimespec.tv_sec * 1000000000 + status.st_mtimespec.tv_nsec;
    identity.mode = status.st_mode;
    identity.is_present = true;
    return identity;
}

static inline bool test_identity_is_exactly(const FileIdentity *a, const FileIdentity *b) {
    return a->is_present == b->is_present && a->device == b->device && a->inode == b->inode && a->size == b->size &&
           a->modified_nanoseconds == b->modified_nanoseconds && a->mode == b->mode;
}

static inline String test_random_bytes(Arena *arena, uint64_t size, uint64_t *seed) {
    uint8_t *bytes = arena_allocate(arena, size, 1);
    ASSERT(bytes != nullptr);
    for (uint64_t offset = 0; offset < size; offset += 1) bytes[offset] = (uint8_t)(random_next(seed) >> 32);
    return {bytes, size};
}

// Appends the UTF-8 form of a Unicode scalar value. Written out here so that the oracle shares no
// code with what is tested.
static inline uint64_t test_utf8_append(uint8_t *bytes, uint32_t code_point) {
    if (code_point < 0x80) {
        bytes[0] = (uint8_t)code_point;
        return 1;
    }
    if (code_point < 0x800) {
        bytes[0] = (uint8_t)(0xC0 | (code_point >> 6));
        bytes[1] = (uint8_t)(0x80 | (code_point & 0x3F));
        return 2;
    }
    if (code_point < 0x10000) {
        bytes[0] = (uint8_t)(0xE0 | (code_point >> 12));
        bytes[1] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
        bytes[2] = (uint8_t)(0x80 | (code_point & 0x3F));
        return 3;
    }
    bytes[0] = (uint8_t)(0xF0 | (code_point >> 18));
    bytes[1] = (uint8_t)(0x80 | ((code_point >> 12) & 0x3F));
    bytes[2] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
    bytes[3] = (uint8_t)(0x80 | (code_point & 0x3F));
    return 4;
}

static inline uint64_t test_utf16_append(uint8_t *bytes, uint32_t code_point, bool is_big_endian) {
    uint32_t units[2] = {code_point, 0};
    uint64_t unit_count = 1;
    if (code_point >= 0x10000) {
        units[0] = 0xD800 + ((code_point - 0x10000) >> 10);
        units[1] = 0xDC00 + ((code_point - 0x10000) & 0x3FF);
        unit_count = 2;
    }
    for (uint64_t unit_index = 0; unit_index < unit_count; unit_index += 1) {
        bytes[unit_index * 2 + (is_big_endian ? 0 : 1)] = (uint8_t)(units[unit_index] >> 8);
        bytes[unit_index * 2 + (is_big_endian ? 1 : 0)] = (uint8_t)(units[unit_index] & 0xFF);
    }
    return unit_count * 2;
}

// A random Unicode scalar value: mostly ASCII with line terminators, and every length of UTF-8.
static inline uint32_t test_random_code_point(uint64_t *seed) {
    uint64_t choice = random_next(seed) % 100;
    uint64_t value = random_next(seed);
    if (choice < 60) return 0x20 + (uint32_t)(value % 0x5F);
    if (choice < 68) return '\n';
    if (choice < 70) return '\r';
    if (choice < 71) return 0;
    if (choice < 80) return 0x80 + (uint32_t)(value % 0x780);
    if (choice < 92) {
        uint32_t code_point = 0x800 + (uint32_t)(value % 0xF800);
        return code_point >= 0xD800 && code_point <= 0xDFFF ? 0xFEFF : code_point;
    }
    return 0x10000 + (uint32_t)(value % 0x100000);
}

// The same random text in UTF-8 and in UTF-16 with a byte order mark.
struct TestText {
    String utf8;
    String utf16;
};

static inline TestText test_random_text(Arena *arena, uint64_t code_point_count, bool is_big_endian, uint64_t *seed) {
    uint8_t *utf8 = arena_allocate(arena, code_point_count * 4, 1);
    uint8_t *utf16 = arena_allocate(arena, code_point_count * 4 + 2, 1);
    ASSERT(utf8 != nullptr && utf16 != nullptr);
    uint64_t utf8_size = 0;
    uint64_t utf16_size = test_utf16_append(utf16, 0xFEFF, is_big_endian);
    for (uint64_t index = 0; index < code_point_count; index += 1) {
        uint32_t code_point = test_random_code_point(seed);
        // A zero directly behind the little-endian mark makes the mark of UTF-32, which is not this text.
        if (index == 0 && code_point == 0) code_point = '0';
        utf8_size += test_utf8_append(utf8 + utf8_size, code_point);
        utf16_size += test_utf16_append(utf16 + utf16_size, code_point, is_big_endian);
    }
    return {{utf8, utf8_size}, {utf16, utf16_size}};
}

static inline uint64_t test_newline_count(String bytes) {
    uint64_t count = 0;
    for (uint64_t offset = 0; offset < bytes.size; offset += 1) count += bytes.data[offset] == '\n' ? 1 : 0;
    return count;
}

// The snapshot of a document that was created from `bytes` and never edited.
static inline DocumentSnapshot test_snapshot_of_bytes(String bytes, Piece *piece) {
    *piece = {};
    piece->size = bytes.size;
    piece->newline_count = test_newline_count(bytes);
    DocumentSnapshot snapshot = {};
    snapshot.pieces = piece;
    snapshot.piece_count = bytes.size > 0 ? 1 : 0;
    snapshot.original_data = bytes.data;
    snapshot.size = bytes.size;
    snapshot.newline_count = piece->newline_count;
    snapshot.change_sequence = 1;
    snapshot.state_id = 1;
    return snapshot;
}

// The size of the next piece of test_snapshot_in_pieces.
static inline uint64_t test_random_piece_size(uint64_t piece_size_limit, uint64_t large_piece_size, uint64_t rest_size,
                                              uint64_t *seed) {
    uint64_t choice = random_next(seed) % 32;
    uint64_t size = 1 + random_next(seed) % piece_size_limit;
    if (choice == 0) size = 0;
    if (choice == 1 && large_piece_size > 0) size = large_piece_size;
    return minimum(size, rest_size);
}

// A snapshot with the content `bytes` the way a document holds it after many edits: pieces of at
// most `piece_size_limit` bytes, a few of them empty and a few `large_piece_size` bytes long when
// that is not 0, which lie in both stores in an order that is not the order of the text.
static inline DocumentSnapshot test_snapshot_in_pieces(String bytes, uint64_t piece_size_limit, uint64_t large_piece_size,
                                                       uint64_t *seed, Arena *arena) {
    uint64_t counting_seed = *seed;
    uint64_t piece_count = 0;
    for (uint64_t offset = 0; offset < bytes.size; piece_count += 1) {
        offset += test_random_piece_size(piece_size_limit, large_piece_size, bytes.size - offset, &counting_seed);
    }
    Piece *pieces = arena_allocate_array<Piece>(arena, piece_count);
    uint32_t *order = arena_allocate_array<uint32_t>(arena, piece_count);
    uint8_t *stores[2] = {arena_allocate(arena, bytes.size, 1), arena_allocate(arena, bytes.size, 1)};
    ASSERT(pieces != nullptr && order != nullptr && stores[0] != nullptr && stores[1] != nullptr);

    uint64_t offset = 0;
    for (uint64_t index = 0; index < piece_count; index += 1) {
        pieces[index].size = test_random_piece_size(piece_size_limit, large_piece_size, bytes.size - offset, seed);
        // Until the stores are filled below, the offset in the text stands where the store offset belongs.
        pieces[index].store_offset = offset & (UINT64_MAX >> 1);
        offset += pieces[index].size;
        order[index] = (uint32_t)index;
    }
    for (uint64_t index = piece_count; index > 1; index -= 1) {
        uint64_t other_index = random_next(seed) % index;
        uint32_t swapped = order[index - 1];
        order[index - 1] = order[other_index];
        order[other_index] = swapped;
    }
    uint64_t store_sizes[2] = {0, 0};
    for (uint64_t index = 0; index < piece_count; index += 1) {
        Piece *piece = &pieces[order[index]];
        uint64_t store_index = random_next(seed) % 2;
        String piece_bytes = {bytes.data + piece->store_offset, piece->size};
        if (piece->size > 0) memcpy(stores[store_index] + store_sizes[store_index], piece_bytes.data, piece_bytes.size);
        piece->store_offset = store_sizes[store_index] & (UINT64_MAX >> 1);
        piece->is_added = store_index & 1;
        piece->newline_count = test_newline_count(piece_bytes);
        store_sizes[store_index] += piece->size;
    }

    DocumentSnapshot snapshot = {};
    snapshot.pieces = pieces;
    snapshot.piece_count = piece_count;
    snapshot.original_data = stores[0];
    snapshot.added_data = stores[1];
    snapshot.size = bytes.size;
    snapshot.newline_count = test_newline_count(bytes);
    snapshot.change_sequence = 1;
    snapshot.state_id = 1;
    return snapshot;
}

static inline FileSaveRequest test_save_request(String path, const DocumentSnapshot *snapshot,
                                                FileIdentity expected_identity) {
    FileSaveRequest request = {};
    request.path = path;
    request.snapshot = snapshot;
    request.encoding = FileEncoding::Utf8;
    request.expected_identity = expected_identity;
    return request;
}

// Saves `text` to `path` as UTF-8 with file_save and returns what file_save returned.
static inline FileResult test_save_text(String path, String text, FileIdentity expected_identity,
                                        bool should_replace_read_only_file, FileSaveOutcome *outcome) {
    Piece piece;
    DocumentSnapshot snapshot = test_snapshot_of_bytes(text, &piece);
    FileSaveRequest request = test_save_request(path, &snapshot, expected_identity);
    request.should_replace_read_only_file = should_replace_read_only_file;
    return file_save(&request, outcome, nullptr);
}

// What became of a child process that ran a save with a fault that ends the process.
struct TestChildOutcome {
    bool is_killed;         // ended by SIGKILL, as the fault does it
    int32_t exit_code;      // 100 + the FileResult when the save returned instead
    int32_t signal_number;  // of any other signal that ended it
};

static inline TestChildOutcome test_child_wait(pid_t child) {
    TestChildOutcome outcome = {};
    int32_t status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child) {
        outcome.exit_code = -1;
    } else if (WIFSIGNALED(status)) {
        outcome.is_killed = WTERMSIG(status) == SIGKILL;
        outcome.signal_number = WTERMSIG(status);
    } else {
        outcome.exit_code = WEXITSTATUS(status);
    }
    return outcome;
}

// Runs file_save in a child process with the process-ending fault at `operation_index`.
static inline TestChildOutcome test_save_in_child(const FileSaveRequest *request, uint64_t operation_index) {
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    ASSERT(child >= 0);
    if (child == 0) {
        file_fault = {FileFaultKind::Exit, operation_index};
        FileSaveOutcome outcome;
        FileResult result = file_save(request, &outcome, nullptr);
        _exit(100 + (int32_t)result);
    }
    return test_child_wait(child);
}

static inline TestChildOutcome test_write_all_in_child(String path, String content, uint64_t operation_index) {
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    ASSERT(child >= 0);
    if (child == 0) {
        file_fault = {FileFaultKind::Exit, operation_index};
        FileResult result = file_write_all(path, content);
        _exit(100 + (int32_t)result);
    }
    return test_child_wait(child);
}

// The bytes that are free for this user on the volume of `path`.
static inline uint64_t test_volume_free_size(String path) {
    struct statfs volume;
    if (statfs(test_c_string(path), &volume) != 0) return 0;
    return (uint64_t)volume.f_bavail * (uint64_t)volume.f_bsize;
}

static inline double test_seconds_since(uint64_t start_nanoseconds) {
    return (double)(time_now_nanoseconds() - start_nanoseconds) / 1e9;
}

static inline double test_megabytes(uint64_t size) {
    return (double)size / (double)(1 << 20);
}

// Sizes of measurements are for the optimized build; elsewhere they only have to reach the same code.
static inline bool test_is_measuring() {
#ifdef __OPTIMIZE__
    return !memory_is_guarded();
#else
    return false;
#endif
}

// Well-formed UTF-8 as the Unicode standard tabulates it (table 3-7), independent of src/text.
static inline bool test_utf8_is_valid(String text) {
    uint64_t offset = 0;
    while (offset < text.size) {
        uint8_t lead = text.data[offset];
        if (lead < 0x80) {
            offset += 1;
            continue;
        }
        uint8_t second_low = 0x80;
        uint8_t second_high = 0xBF;
        uint64_t size = 0;
        if (lead >= 0xC2 && lead <= 0xDF) {
            size = 2;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            size = 3;
            if (lead == 0xE0) second_low = 0xA0;
            if (lead == 0xED) second_high = 0x9F;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            size = 4;
            if (lead == 0xF0) second_low = 0x90;
            if (lead == 0xF4) second_high = 0x8F;
        } else {
            return false;
        }
        if (text.size - offset < size) return false;
        if (text.data[offset + 1] < second_low || text.data[offset + 1] > second_high) return false;
        for (uint64_t index = 2; index < size; index += 1) {
            if ((text.data[offset + index] & 0xC0) != 0x80) return false;
        }
        offset += size;
    }
    return true;
}

// Says which round of a randomized test broke an expectation, so that it can be run again.
static inline void test_report_round(const char *test_name, uint64_t seed, uint64_t round, uint64_t failure_count_before) {
    if (test_failure_count == failure_count_before) return;
    fprintf(stderr, "%s: failed with seed %llu in round %llu\n", test_name, (unsigned long long)seed,
            (unsigned long long)round);
}

constexpr int32_t TEST_WRITE_REFUSED_EXIT_CODE = 42;

// The entry point the OS demands for a signal.
static inline void test_write_refused_exit(int32_t) {
    _exit(TEST_WRITE_REFUSED_EXIT_CODE);
}

// True when writing to `byte` faults. A child process tries it; it catches the signal so that the
// system writes no crash report about a crash that is expected.
static inline bool test_memory_is_write_protected(const uint8_t *byte) {
    fflush(stdout);
    fflush(stderr);
    pid_t child = fork();
    ASSERT(child >= 0);
    if (child == 0) {
        signal(SIGBUS, test_write_refused_exit);
        signal(SIGSEGV, test_write_refused_exit);
        *(volatile uint8_t *)(uintptr_t)byte = 1;
        _exit(0);
    }
    return test_child_wait(child).exit_code == TEST_WRITE_REFUSED_EXIT_CODE;
}

// Disk images. A test that needs a volume with another file system than the one of $TMPDIR makes
// an image below its own directory and attaches it there, without a password and without showing
// it in the Finder. That happens only when the environment variable CX_TEST_DISK_IMAGES is set, so
// that an ordinary test run mounts nothing.
static inline bool test_disk_images_are_requested() {
    const char *value = getenv("CX_TEST_DISK_IMAGES");
    return value != nullptr && value[0] != 0;
}

struct TestVolume {
    String image_path;
    String path;   // where the volume is mounted
    bool is_attached;
};

static inline void test_command_append_quoted(StringBuilder *command, String text) {
    string_builder_append_byte(command, '\'');
    string_builder_append(command, text);
    string_builder_append_byte(command, '\'');
}

// Makes an image of `megabyte_count` MB with the file system that "hdiutil create -fs" knows as
// `file_system` and attaches it at "<directory of the test>/volume". False when hdiutil fails.
static inline bool test_volume_attach(TestFiles *files, const char *file_system, uint64_t megabyte_count,
                                      TestVolume *volume) {
    *volume = {};
    volume->image_path = test_path(files, "disk-image.sparseimage");
    volume->path = test_path(files, "volume");
    if (mkdir(test_c_string(volume->path), 0755) != 0) return false;
    StringBuilder command = string_builder_create(4 * PATH_MAX, &files->arena);
    string_builder_append(&command, string_literal("/usr/bin/hdiutil create -quiet -type SPARSE -volname CXTEST -size "));
    string_builder_append_uint64(&command, megabyte_count);
    string_builder_append(&command, string_literal("m -fs "));
    test_command_append_quoted(&command, string_from_c_string(file_system));
    string_builder_append_byte(&command, ' ');
    test_command_append_quoted(&command, test_path(files, "disk-image"));
    if (test_command_run(string_builder_string(&command), &files->arena, 0, nullptr) != 0) return false;

    command.size = 0;
    string_builder_append(&command, string_literal("/usr/bin/hdiutil attach -quiet -nobrowse -noautoopen -mountpoint "));
    test_command_append_quoted(&command, volume->path);
    string_builder_append_byte(&command, ' ');
    test_command_append_quoted(&command, volume->image_path);
    if (test_command_run(string_builder_string(&command), &files->arena, 0, nullptr) != 0) return false;
    volume->is_attached = true;
    return true;
}

// Detaches the volume. False when it was in use and had to be taken away by force.
static inline bool test_volume_detach(TestFiles *files, TestVolume *volume) {
    if (!volume->is_attached) return true;
    volume->is_attached = false;
    StringBuilder command = string_builder_create(2 * PATH_MAX, &files->arena);
    string_builder_append(&command, string_literal("/usr/bin/hdiutil detach -quiet "));
    test_command_append_quoted(&command, volume->path);
    if (test_command_run(string_builder_string(&command), &files->arena, 0, nullptr) == 0) return true;
    command.size = 0;
    string_builder_append(&command, string_literal("/usr/bin/hdiutil detach -quiet -force "));
    test_command_append_quoted(&command, volume->path);
    test_command_run(string_builder_string(&command), &files->arena, 0, nullptr);
    return false;
}

// The number of descriptors this process has open, of the first 1024: equal before and after a
// call that closed everything it opened.
static inline uint32_t test_open_descriptor_count() {
    uint32_t count = 0;
    for (int32_t descriptor = 0; descriptor < 1024; descriptor += 1) {
        if (fcntl(descriptor, F_GETFD) != -1) count += 1;
    }
    return count;
}

// Runs `command` with `path` in single quotes behind it and checks that it succeeded. Commands such
// as chmod and chflags follow a symbolic link, so what `path` names must lie inside a test
// directory with every link resolved: otherwise the command is not run and the test fails.
static inline void test_command_run_with_path(TestFiles *files, const char *command, String path) {
    bool is_inside = test_path_resolves_inside_test_directory(path);
    CHECK(is_inside);
    if (!is_inside) return;
    StringBuilder builder = string_builder_create(PATH_MAX + 256, &files->arena);
    string_builder_append(&builder, string_from_c_string(command));
    string_builder_append(&builder, string_literal(" '"));
    string_builder_append(&builder, path);
    string_builder_append(&builder, string_literal("'"));
    CHECK(test_command_run(string_builder_string(&builder), &files->arena, 0, nullptr) == 0);
}
