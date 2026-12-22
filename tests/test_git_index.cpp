#include <CommonCrypto/CommonDigest.h>
#include <cstdio>
#include <fcntl.h>
#include <libproc.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "base/string.h"
#include "git/git_index.h"
#include "git/git_objects.h"
#include "test.h"
#include "test_git_index_ignore.h"

// The oracle is the git program: `git ls-files --stage --debug` prints every field of every entry
// of an index, whoever wrote the file. Indexes that git writes are read by git_index_read and
// compared with what git prints; indexes that the test writes byte by byte (index_file_build) are
// read by git as well, so that the test's own writer is checked before anything relies on it.

constexpr uint32_t DEBUG_FLAG_ASSUMED_UNCHANGED = 0x8000;
constexpr uint32_t DEBUG_FLAG_STAGE_SHIFT = 12;
constexpr uint32_t DEBUG_FLAG_INTENT_TO_ADD = 1u << 29;
constexpr uint32_t DEBUG_FLAG_SKIPPED_IN_WORK_TREE = 1u << 30;

// One entry as the test expects git_index_read to return it.
struct ExpectedEntry {
    String path;
    uint8_t id[GIT_SHA256_SIZE];
    uint32_t mode;
    uint32_t size;
    uint32_t modified_seconds;
    uint32_t modified_nanoseconds;
    uint32_t changed_seconds;
    uint32_t changed_nanoseconds;
    uint32_t device;
    uint32_t inode;
    uint32_t user_id;
    uint32_t group_id;
    uint8_t stage;
    bool is_assumed_unchanged;
    bool is_skipped_in_work_tree;
    bool is_intent_to_add;
};

struct IndexFixture {
    GitFixture git;
    Arena arena;   // scratch of one test; every test rewinds it to 0 when it starts
    uint32_t repository_count;
};

static IndexFixture index_fixture_create() {
    IndexFixture fixture = {};
    fixture.git = git_fixture_create();
    fixture.arena = arena_create(3ull << 30);
    return fixture;
}

static void index_fixture_destroy(IndexFixture *fixture) {
    arena_destroy(&fixture->arena);
    git_fixture_destroy(&fixture->git);
}

static void git_run(IndexFixture *fixture, String repository_path, String arguments) {
    int32_t status = git_fixture_run(&fixture->git, repository_path, arguments, &fixture->arena, 0, nullptr);
    if (status != 0) {
        fprintf(stderr, "git failed with status %d: ", status);
        test_print_bytes(arguments);
        fprintf(stderr, "\n");
    }
    CHECK(status == 0);
}

// A new repository below the fixture's directory. `init_options` goes to `git init`.
static String repository_create(IndexFixture *fixture, String init_options) {
    StringBuilder name = string_builder_create(64, &fixture->git.arena);
    string_builder_append(&name, string_literal("repository"));
    string_builder_append_uint64(&name, fixture->repository_count);
    fixture->repository_count += 1;
    StringBuilder arguments = string_builder_create(256, &fixture->arena);
    string_builder_append(&arguments, string_literal("init -q "));
    string_builder_append(&arguments, init_options);
    string_builder_append_byte(&arguments, ' ');
    string_builder_append(&arguments, string_builder_string(&name));
    git_run(fixture, fixture->git.root_path, string_builder_string(&arguments));
    String repository_path = path_join(fixture->git.root_path, string_builder_string(&name), &fixture->git.arena);
    // The tests look at the bytes git wrote, so git is kept from rewriting the index on its own.
    git_run(fixture, repository_path, string_literal("config core.precomposeunicode false"));
    git_run(fixture, repository_path, string_literal("config gc.auto 0"));
    return repository_path;
}

static String repository_index_path(IndexFixture *fixture, String repository_path) {
    return path_join(repository_path, string_literal(".git/index"), &fixture->arena);
}

static void repository_write_file(IndexFixture *fixture, String repository_path, String relative_path, String content) {
    String directory_path = path_directory(relative_path);
    git_fixture_create_directories(&fixture->git, repository_path, directory_path, &fixture->arena);
    git_fixture_write_file(&fixture->git, path_join(repository_path, relative_path, &fixture->arena), content);
}

// Runs git with `input` as its standard input.
static void git_run_with_input(IndexFixture *fixture, String repository_path, String arguments, String input) {
    String input_path = path_join(fixture->git.root_path, string_literal("git-input"), &fixture->arena);
    git_fixture_write_file(&fixture->git, input_path, input);
    StringBuilder command = string_builder_create(arguments.size + input_path.size * 4 + 64, &fixture->arena);
    string_builder_append(&command, arguments);
    string_builder_append(&command, string_literal(" < "));
    shell_append_quoted(&command, input_path);
    git_run(fixture, repository_path, string_builder_string(&command));
}

// Reads a number in `base` at `*offset` and moves the offset behind it. False when there is no digit.
static bool text_read_number(String text, uint32_t base, uint64_t *offset, uint32_t *value) {
    uint64_t result = 0;
    uint64_t digit_count = 0;
    while (*offset < text.size) {
        uint8_t byte = text.data[*offset];
        uint32_t digit = 0;
        if (byte >= '0' && byte <= '9') {
            digit = (uint32_t)(byte - '0');
        } else if (byte >= 'a' && byte <= 'f') {
            digit = (uint32_t)(byte - 'a') + 10;
        } else {
            break;
        }
        if (digit >= base) break;
        result = result * base + digit;
        if (result > UINT32_MAX) return false;
        digit_count += 1;
        *offset += 1;
    }
    *value = (uint32_t)result;
    return digit_count > 0;
}

static bool text_skip(String text, const char *expected, uint64_t *offset) {
    String expected_text = string_from_c_string(expected);
    if (!string_starts_with(string_slice(text, *offset, text.size), expected_text)) return false;
    *offset += expected_text.size;
    return true;
}

// Parses what `git ls-files --stage --debug -z` printed. False when the text is not of that form.
static bool debug_listing_parse(String listing, uint32_t object_id_size, Arena *arena, ExpectedEntry **entries,
                                uint32_t *entry_count) {
    uint32_t capacity = 0;
    for (uint64_t offset = 0; offset < listing.size; offset += 1) capacity += listing.data[offset] == 0 ? 1 : 0;
    ExpectedEntry *items = arena_allocate_array<ExpectedEntry>(arena, capacity);
    uint32_t count = 0;
    uint64_t offset = 0;
    while (offset < listing.size) {
        if (count >= capacity) return false;
        ExpectedEntry *entry = &items[count];
        uint32_t stage = 0;
        uint32_t flags = 0;
        if (!text_read_number(listing, 8, &offset, &entry->mode) || !text_skip(listing, " ", &offset)) return false;
        for (uint32_t byte_index = 0; byte_index < object_id_size; byte_index += 1) {
            uint64_t digits_end_offset = offset + 2;
            String digits = string_slice(listing, offset, digits_end_offset);
            uint64_t byte = 0;
            if (digits.size != 2 || !string_parse_hexadecimal_uint64(digits, &byte)) return false;
            entry->id[byte_index] = (uint8_t)byte;
            offset = digits_end_offset;
        }
        if (!text_skip(listing, " ", &offset) || !text_read_number(listing, 10, &offset, &stage)) return false;
        if (!text_skip(listing, "\t", &offset)) return false;
        uint64_t path_end_offset = string_find_byte(listing, 0, offset);
        if (path_end_offset == INVALID_OFFSET) return false;
        entry->path = string_slice(listing, offset, path_end_offset);
        offset = path_end_offset + 1;
        bool is_complete =
            text_skip(listing, "  ctime: ", &offset) && text_read_number(listing, 10, &offset, &entry->changed_seconds) &&
            text_skip(listing, ":", &offset) && text_read_number(listing, 10, &offset, &entry->changed_nanoseconds) &&
            text_skip(listing, "\n  mtime: ", &offset) && text_read_number(listing, 10, &offset, &entry->modified_seconds) &&
            text_skip(listing, ":", &offset) && text_read_number(listing, 10, &offset, &entry->modified_nanoseconds) &&
            text_skip(listing, "\n  dev: ", &offset) && text_read_number(listing, 10, &offset, &entry->device) &&
            text_skip(listing, "\tino: ", &offset) && text_read_number(listing, 10, &offset, &entry->inode) &&
            text_skip(listing, "\n  uid: ", &offset) && text_read_number(listing, 10, &offset, &entry->user_id) &&
            text_skip(listing, "\tgid: ", &offset) && text_read_number(listing, 10, &offset, &entry->group_id) &&
            text_skip(listing, "\n  size: ", &offset) && text_read_number(listing, 10, &offset, &entry->size) &&
            text_skip(listing, "\tflags: ", &offset) && text_read_number(listing, 16, &offset, &flags) &&
            text_skip(listing, "\n", &offset);
        if (!is_complete || stage > 3 || stage != ((flags >> DEBUG_FLAG_STAGE_SHIFT) & 3)) return false;
        entry->stage = (uint8_t)stage;
        entry->is_assumed_unchanged = (flags & DEBUG_FLAG_ASSUMED_UNCHANGED) != 0;
        entry->is_skipped_in_work_tree = (flags & DEBUG_FLAG_SKIPPED_IN_WORK_TREE) != 0;
        entry->is_intent_to_add = (flags & DEBUG_FLAG_INTENT_TO_ADD) != 0;
        count += 1;
    }
    *entries = items;
    *entry_count = count;
    return true;
}

// What git reads from the index of a repository, or false when git refuses the index.
static bool git_list_entries(IndexFixture *fixture, String repository_path, uint32_t object_id_size, ExpectedEntry **entries,
                             uint32_t *entry_count) {
    struct stat status;
    uint64_t index_size = 0;
    if (stat(git_fixture_c_path(&fixture->git, repository_index_path(fixture, repository_path), &fixture->arena), &status) ==
        0) {
        index_size = (uint64_t)status.st_size;
    }
    // --sparse keeps git from replacing the directory entries of a sparse index by the files below them.
    String listing = {};
    int32_t exit_status =
        git_fixture_run(&fixture->git, repository_path, string_literal("ls-files --sparse --stage --debug -z"),
                        &fixture->arena, index_size * 6 + 65536, &listing);
    if (exit_status != 0) return false;
    bool is_parsed = debug_listing_parse(listing, object_id_size, &fixture->arena, entries, entry_count);
    CHECK(is_parsed);
    return is_parsed;
}

static void expected_entry_print(const ExpectedEntry *expected) {
    fprintf(stderr, "  expected %o stage %u size %u path ", expected->mode, expected->stage, expected->size);
    test_print_bytes(string_slice(expected->path, 0, 200));
    fprintf(stderr, "\n");
}

static bool entry_equals_expected(const GitIndexEntry *entry, const ExpectedEntry *expected, uint32_t object_id_size) {
    GitObjectId expected_id = {};
    memcpy(expected_id.bytes, expected->id, object_id_size);
    return string_equals(entry->path, expected->path) && entry->path.data[entry->path.size] == 0 &&
           memcmp(entry->id.bytes, expected_id.bytes, GIT_SHA256_SIZE) == 0 && entry->mode == expected->mode &&
           entry->size == expected->size && entry->modified_seconds == expected->modified_seconds &&
           entry->modified_nanoseconds == expected->modified_nanoseconds &&
           entry->changed_seconds == expected->changed_seconds &&
           entry->changed_nanoseconds == expected->changed_nanoseconds && entry->device == expected->device &&
           entry->inode == expected->inode && entry->user_id == expected->user_id && entry->group_id == expected->group_id &&
           entry->stage == expected->stage && entry->is_assumed_unchanged == expected->is_assumed_unchanged &&
           entry->is_skipped_in_work_tree == expected->is_skipped_in_work_tree &&
           entry->is_intent_to_add == expected->is_intent_to_add;
}

// Checks every entry of `index` against `expected`, and the order the header promises.
static void check_entries(const GitIndex *index, const ExpectedEntry *expected, uint32_t expected_count,
                          uint32_t object_id_size) {
    CHECK(index->entry_count == expected_count);
    if (index->entry_count != expected_count) return;
    uint32_t difference_count = 0;
    for (uint32_t entry_index = 0; entry_index < expected_count; entry_index += 1) {
        const GitIndexEntry *entry = &index->entries[entry_index];
        if (!entry_equals_expected(entry, &expected[entry_index], object_id_size)) {
            difference_count += 1;
            if (difference_count <= 5) {
                fprintf(stderr, "entry %u differs\n", entry_index);
                expected_entry_print(&expected[entry_index]);
            }
        }
        if (entry_index > 0) {
            const GitIndexEntry *previous = &index->entries[entry_index - 1];
            int32_t order = string_compare(previous->path, entry->path);
            if (order > 0 || (order == 0 && (previous->stage == 0 || previous->stage >= entry->stage)))
                difference_count += 1;
        }
    }
    CHECK(difference_count == 0);
}

// The most physical memory the process has had in use at one time.
static uint64_t process_peak_memory_size() {
    struct rusage_info_v4 info = {};
    CHECK(proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&info) == 0);
    return info.ri_lifetime_max_phys_footprint;
}

static bool index_is_zero_filled(const GitIndex *index) {
    GitIndex zero_filled = {};
    return memcmp(index, &zero_filled, sizeof(GitIndex)) == 0;
}

static uint32_t bytes_read_uint32(const uint8_t *data) {
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) | ((uint32_t)data[2] << 8) | (uint32_t)data[3];
}

// Whether the extension `name` follows the entries of the index file `file`, found by its name
// alone, which is enough for a file that git wrote.
static bool index_file_has_extension(String file, const char *name) {
    return string_find(file, string_from_c_string(name), 12) != INVALID_OFFSET;
}

// Reads the index of a repository and compares it with what git lists. `expected_version` is 0 when
// the test does not care. Returns the number of entries.
static uint32_t check_repository(IndexFixture *fixture, String repository_path, uint32_t object_id_size,
                                 uint32_t expected_version) {
    String index_path = repository_index_path(fixture, repository_path);
    struct stat status_before;
    CHECK(stat(git_fixture_c_path(&fixture->git, index_path, &fixture->arena), &status_before) == 0);
    GitIndex index;
    memset(&index, 0xa5, sizeof(index));
    GitResult result = git_index_read(&index, index_path, object_id_size);
    CHECK(result == GitResult::Ok);
    if (result != GitResult::Ok) return 0;

    String file = {};
    test_file_read(index_path, &fixture->arena, &file);
    CHECK(file.size >= 12);
    if (file.size >= 12) CHECK(index.version == bytes_read_uint32(file.data + 4));
    if (expected_version != 0) CHECK(index.version == expected_version);
    int64_t modified_nanoseconds =
        (int64_t)status_before.st_mtimespec.tv_sec * 1000000000 + status_before.st_mtimespec.tv_nsec;
    CHECK(index.file_modified_nanoseconds == modified_nanoseconds);
    CHECK(index.file_fingerprint == git_index_file_fingerprint((uint64_t)status_before.st_dev,
                                                               (uint64_t)status_before.st_ino,
                                                               (uint64_t)status_before.st_size, modified_nanoseconds));
    CHECK(index.file_fingerprint != 0);
    CHECK(index.arena.used_size == index.arena.reserved_size ||
          index.arena.reserved_size - index.arena.used_size < (1 << 14));

    ExpectedEntry *expected = nullptr;
    uint32_t expected_count = 0;
    bool is_listed = git_list_entries(fixture, repository_path, object_id_size, &expected, &expected_count);
    CHECK(is_listed);
    if (is_listed) check_entries(&index, expected, expected_count, object_id_size);

    uint32_t entry_count = index.entry_count;
    git_index_destroy(&index);
    CHECK(index_is_zero_filled(&index));
    git_index_destroy(&index);
    return entry_count;
}

static void check_read_fails(String index_path, uint32_t object_id_size, GitResult expected_result) {
    GitIndex index;
    memset(&index, 0xa5, sizeof(index));
    GitResult result = git_index_read(&index, index_path, object_id_size);
    if (result != expected_result) fprintf(stderr, "result %u, expected %u\n", (uint32_t)result, (uint32_t)expected_result);
    CHECK(result == expected_result);
    CHECK(index_is_zero_filled(&index));
    git_index_destroy(&index);
}

static void test_missing_file(IndexFixture *fixture) {
    arena_rewind(&fixture->arena, 0);
    String repository_path = repository_create(fixture, String{});
    String index_path = repository_index_path(fixture, repository_path);
    check_read_fails(index_path, GIT_SHA1_SIZE, GitResult::NotFound);
    check_read_fails(index_path, GIT_SHA256_SIZE, GitResult::NotFound);
    check_read_fails(path_join(index_path, string_literal("below"), &fixture->arena), GIT_SHA1_SIZE, GitResult::NotFound);
    check_read_fails(String{}, GIT_SHA1_SIZE, GitResult::NotFound);
    check_read_fails(string_literal("/dev/null/index"), GIT_SHA1_SIZE, GitResult::NotFound);
    check_read_fails(string_literal("index\0x"), GIT_SHA1_SIZE, GitResult::NotFound);
    uint64_t long_size = 5000;
    uint8_t *long_path = arena_allocate(&fixture->arena, long_size, 1);
    memset(long_path, 'x', long_size);
    long_path[0] = '/';
    check_read_fails(String{long_path, long_size}, GIT_SHA1_SIZE, GitResult::NotFound);
    check_read_fails(String{long_path, 1023}, GIT_SHA1_SIZE, GitResult::NotFound);
    check_read_fails(String{long_path, 1024}, GIT_SHA1_SIZE, GitResult::NotFound);

    // A directory, a pipe without a writer and a symbolic link that leads nowhere in the place of the index.
    check_read_fails(repository_path, GIT_SHA1_SIZE, GitResult::SystemError);
    CHECK(mkfifo(git_fixture_c_path(&fixture->git, index_path, &fixture->arena), 0644) == 0);
    check_read_fails(index_path, GIT_SHA1_SIZE, GitResult::SystemError);
    CHECK(unlink(git_fixture_c_path(&fixture->git, index_path, &fixture->arena)) == 0);
    CHECK(symlink("nowhere", git_fixture_c_path(&fixture->git, index_path, &fixture->arena)) == 0);
    check_read_fails(index_path, GIT_SHA1_SIZE, GitResult::NotFound);
    CHECK(unlink(git_fixture_c_path(&fixture->git, index_path, &fixture->arena)) == 0);

    // A file that may not be read, unless the test runs as a user who may read everything.
    git_fixture_write_file(&fixture->git, index_path, string_literal("DIRC"));
    CHECK(chmod(git_fixture_c_path(&fixture->git, index_path, &fixture->arena), 0) == 0);
    if (geteuid() != 0) check_read_fails(index_path, GIT_SHA1_SIZE, GitResult::SystemError);
    CHECK(chmod(git_fixture_c_path(&fixture->git, index_path, &fixture->arena), 0644) == 0);
    check_read_fails(index_path, GIT_SHA1_SIZE, GitResult::Corrupt);
    git_fixture_write_file(&fixture->git, index_path, String{});
    check_read_fails(index_path, GIT_SHA1_SIZE, GitResult::Corrupt);
    CHECK(unlink(git_fixture_c_path(&fixture->git, index_path, &fixture->arena)) == 0);

    GitIndex index = {};
    git_index_destroy(&index);
    CHECK(index_is_zero_filled(&index));
    CHECK(git_index_find(&index, string_literal("a"), 0) == INVALID_INDEX);
}

// Adds files with real stat() values, so that every field of an entry differs from zero.
static void repository_add_some_files(IndexFixture *fixture, String repository_path) {
    repository_write_file(fixture, repository_path, string_literal("README"), string_literal("read me\n"));
    repository_write_file(fixture, repository_path, string_literal("source/main.c"),
                          string_literal("int main() { return 0; }\n"));
    repository_write_file(fixture, repository_path, string_literal("source/main.h"), string_literal(""));
    repository_write_file(fixture, repository_path, string_literal("source/deep/er/file with space.txt"),
                          string_literal("x"));
    repository_write_file(fixture, repository_path, string_literal("script.sh"), string_literal("#!/bin/sh\n"));
    CHECK(chmod(git_fixture_c_path(&fixture->git, path_join(repository_path, string_literal("script.sh"), &fixture->arena),
                                   &fixture->arena),
                0755) == 0);
    CHECK(symlink("README",
                  git_fixture_c_path(&fixture->git, path_join(repository_path, string_literal("link"), &fixture->arena),
                                     &fixture->arena)) == 0);
    git_run(fixture, repository_path, string_literal("add ."));
}

static void repository_set_index_version(IndexFixture *fixture, String repository_path, uint32_t version) {
    StringBuilder arguments = string_builder_create(64, &fixture->arena);
    string_builder_append(&arguments, string_literal("update-index --index-version "));
    string_builder_append_uint64(&arguments, version);
    git_run(fixture, repository_path, string_builder_string(&arguments));
}

static void test_versions(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    uint32_t far_time_count = 0;
    String repository_path = repository_create(fixture, init_options);
    repository_add_some_files(fixture, repository_path);
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 6);
    // Without an entry that needs extended flags git writes version 2 when asked for 3.
    repository_set_index_version(fixture, repository_path, 3);
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 6);
    repository_set_index_version(fixture, repository_path, 4);
    CHECK(check_repository(fixture, repository_path, object_id_size, 4) == 6);

    // Modification times near and beyond what 64 bits of nanoseconds hold, as far as the file system keeps them.
    const int64_t times[] = {9000000000, 20000000000, -20000000000};
    for (uint32_t time_index = 0; time_index < 3; time_index += 1) {
        struct timeval file_times[2] = {};
        file_times[0].tv_sec = (time_t)times[time_index];
        file_times[1].tv_sec = (time_t)times[time_index];
        String index_path = repository_index_path(fixture, repository_path);
        const char *c_path = git_fixture_c_path(&fixture->git, index_path, &fixture->arena);
        struct stat status;
        if (utimes(c_path, file_times) != 0 || stat(c_path, &status) != 0 || status.st_mtimespec.tv_sec != times[time_index])
            continue;
        int64_t expected_nanoseconds = times[time_index] * 1000000000 + status.st_mtimespec.tv_nsec;
        if (time_index > 0) expected_nanoseconds = time_index == 1 ? INT64_MAX : INT64_MIN;
        GitIndex index = {};
        CHECK(git_index_read(&index, index_path, object_id_size) == GitResult::Ok);
        CHECK(index.entry_count == 6 && index.file_modified_nanoseconds == expected_nanoseconds);
        CHECK(index.file_fingerprint != 0);
        git_index_destroy(&index);
        far_time_count += 1;
    }
    CHECK(far_time_count >= 1);

    // The other object id size reads another layout, which the checksum does not survive.
    check_read_fails(repository_index_path(fixture, repository_path),
                     object_id_size == GIT_SHA1_SIZE ? GIT_SHA256_SIZE : GIT_SHA1_SIZE, GitResult::Corrupt);
}

// The id, as hexadecimal digits, of a blob with `content` that the repository holds afterwards.
static String repository_write_blob(IndexFixture *fixture, String repository_path, String content) {
    String content_path = path_join(fixture->git.root_path, string_literal("blob-content"), &fixture->arena);
    git_fixture_write_file(&fixture->git, content_path, content);
    StringBuilder arguments = string_builder_create(content_path.size * 4 + 64, &fixture->arena);
    string_builder_append(&arguments, string_literal("hash-object -w "));
    shell_append_quoted(&arguments, content_path);
    String output = {};
    CHECK(git_fixture_run(&fixture->git, repository_path, string_builder_string(&arguments), &fixture->arena, 256,
                          &output) == 0);
    return string_trim(output);
}

// Appends one record for `git update-index -z --index-info`.
static void index_info_append(StringBuilder *input, const char *mode, String blob_id, uint32_t stage, String path) {
    string_builder_append(input, string_from_c_string(mode));
    string_builder_append_byte(input, ' ');
    string_builder_append(input, blob_id);
    string_builder_append_byte(input, ' ');
    string_builder_append_uint64(input, stage);
    string_builder_append_byte(input, '\t');
    string_builder_append(input, path);
    string_builder_append_byte(input, 0);
}

static void test_flags(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    String repository_path = repository_create(fixture, init_options);
    repository_add_some_files(fixture, repository_path);
    String first_id = repository_write_blob(fixture, repository_path, string_literal("first\n"));
    String second_id = repository_write_blob(fixture, repository_path, string_literal("second\n"));

    // Unresolved merges: all three sides, and the pairs that a removal on one side leaves.
    StringBuilder input = string_builder_create(4096, &fixture->arena);
    index_info_append(&input, "100644", first_id, 1, string_literal("conflict/all"));
    index_info_append(&input, "100644", second_id, 2, string_literal("conflict/all"));
    index_info_append(&input, "100755", first_id, 3, string_literal("conflict/all"));
    index_info_append(&input, "100644", first_id, 1, string_literal("conflict/removed by them"));
    index_info_append(&input, "100644", second_id, 2, string_literal("conflict/removed by them"));
    index_info_append(&input, "100644", first_id, 1, string_literal("conflict/removed by us"));
    index_info_append(&input, "120000", second_id, 3, string_literal("conflict/removed by us"));
    index_info_append(&input, "100644", first_id, 2, string_literal("conflict/added by both"));
    index_info_append(&input, "100644", second_id, 3, string_literal("conflict/added by both"));
    index_info_append(&input, "160000", first_id, 0, string_literal("submodule"));
    git_run_with_input(fixture, repository_path, string_literal("update-index -z --index-info"),
                       string_builder_string(&input));
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 16);
    repository_set_index_version(fixture, repository_path, 4);
    CHECK(check_repository(fixture, repository_path, object_id_size, 4) == 16);
    repository_set_index_version(fixture, repository_path, 2);

    git_run(fixture, repository_path, string_literal("update-index --assume-unchanged README source/main.h"));
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 16);

    // Extended flags need version 3 at least, whatever version was asked for.
    repository_write_file(fixture, repository_path, string_literal("intended"), string_literal("not staged yet\n"));
    repository_write_file(fixture, repository_path, string_literal("source/intended too"),
                          string_literal("not staged yet\n"));
    git_run(fixture, repository_path, string_literal("add -N intended 'source/intended too'"));
    CHECK(check_repository(fixture, repository_path, object_id_size, 3) == 18);
    git_run(fixture, repository_path, string_literal("update-index --skip-worktree source/main.c script.sh README"));
    CHECK(check_repository(fixture, repository_path, object_id_size, 3) == 18);
    repository_set_index_version(fixture, repository_path, 4);
    CHECK(check_repository(fixture, repository_path, object_id_size, 4) == 18);

    GitIndex index = {};
    CHECK(git_index_read(&index, repository_index_path(fixture, repository_path), object_id_size) == GitResult::Ok);
    uint32_t entry_index = git_index_find(&index, string_literal("README"), 0);
    CHECK(entry_index != INVALID_INDEX && index.entries[entry_index].is_assumed_unchanged &&
          index.entries[entry_index].is_skipped_in_work_tree && !index.entries[entry_index].is_intent_to_add);
    entry_index = git_index_find(&index, string_literal("intended"), 0);
    CHECK(entry_index != INVALID_INDEX && index.entries[entry_index].is_intent_to_add &&
          !index.entries[entry_index].is_skipped_in_work_tree && !index.entries[entry_index].is_assumed_unchanged);
    entry_index = git_index_find(&index, string_literal("conflict/removed by us"), 3);
    CHECK(entry_index != INVALID_INDEX && index.entries[entry_index].stage == 3 &&
          index.entries[entry_index].mode == GIT_MODE_SYMBOLIC_LINK);
    CHECK(git_index_find(&index, string_literal("conflict/removed by us"), 2) == INVALID_INDEX);
    CHECK(git_index_find(&index, string_literal("conflict/removed by us"), 0) == INVALID_INDEX);
    entry_index = git_index_find(&index, string_literal("submodule"), 0);
    CHECK(entry_index != INVALID_INDEX && index.entries[entry_index].mode == GIT_MODE_SUBMODULE);
    CHECK(git_index_find(&index, string_literal("conflict"), 0) == INVALID_INDEX);
    CHECK(git_index_find(&index, String{}, 0) == INVALID_INDEX);
    // Every entry is found at its own index, and nothing is found between two entries.
    for (uint32_t index_of_entry = 0; index_of_entry < index.entry_count; index_of_entry += 1) {
        const GitIndexEntry *entry = &index.entries[index_of_entry];
        CHECK(git_index_find(&index, entry->path, entry->stage) == index_of_entry);
        CHECK(git_index_find(&index, string_slice(entry->path, 0, entry->path.size - 1), entry->stage) == INVALID_INDEX);
    }
    git_index_destroy(&index);
}

// The path sizes around 4095, from which on the 12 bits that hold the size of a path overflow.
static void test_long_paths(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    String repository_path = repository_create(fixture, init_options);
    String blob_id = repository_write_blob(fixture, repository_path, string_literal("content\n"));
    const uint64_t path_sizes[] = {1, 2, 255, 1023, 1024, 4093, 4094, 4095, 4096, 4097, 8191, 8192, 70000};
    uint64_t path_count = sizeof(path_sizes) / sizeof(path_sizes[0]);
    StringBuilder input = string_builder_create(1 << 20, &fixture->arena);
    // Three families: one long component, many components, and long paths that differ only at the
    // end, which version 4 stores as a few bytes each.
    for (uint32_t family = 0; family < 3; family += 1) {
        for (uint64_t path_index = 0; path_index < path_count; path_index += 1) {
            uint64_t path_size = path_sizes[path_index];
            uint8_t *path = arena_allocate(&fixture->arena, path_size, 1);
            for (uint64_t offset = 0; offset < path_size; offset += 1) {
                path[offset] = (uint8_t)('a' + family);
                if (family == 1 && offset % 7 == 6 && offset + 1 < path_size) path[offset] = '/';
            }
            if (family == 2 && path_size >= 3) path[path_size - 2] = '/';
            index_info_append(&input, "100644", blob_id, 0, String{path, path_size});
        }
    }
    CHECK(!input.is_truncated);
    git_run_with_input(fixture, repository_path, string_literal("update-index -z --index-info"),
                       string_builder_string(&input));
    // The path of 4094 bytes with many components is a directory of the longer ones, which replace it.
    uint32_t expected_count = (uint32_t)path_count * 3 - 1;
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == expected_count);
    repository_set_index_version(fixture, repository_path, 4);
    CHECK(check_repository(fixture, repository_path, object_id_size, 4) == expected_count);
}

// Paths are bytes: everything but a zero byte may occur in them, and git sorts them as unsigned bytes.
static void test_unusual_paths(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    String repository_path = repository_create(fixture, init_options);
    String blob_id = repository_write_blob(fixture, repository_path, string_literal("content\n"));
    const char *const paths[] = {
        "line\nfeed",
        "tab\tcharacter",
        "carriage\rreturn",
        "\"quoted\"",
        "back\\slash",
        "'single'",
        " leading space",
        "trailing space ",
        "-dash",
        "*?[star]",
        "\x01\x02\x03",
        "\x7f",
        "\x80",
        "\xff",
        "\xff\xfe\xfd",
        "\xc3\xa4 precomposed",
        "a\xcc\x88 decomposed",
        "\xf0\x9f\x98\x80",
        "\xc3\x28 invalid",
        "\xed\xa0\x80 surrogate",
        "dir/\xff/\x01",
        "dir/\x80",
        "dir.txt",
        "dir-",
        "dir0",
        "a",
        "a.b",
        "a0",
        "A",
        "~",
        "...",
        "..a",
        "a..",
        ".a/.b",
        "$(echo)",
        "`x`",
        "#",
        "!",
        "\xe2\x80\x8b",
        "COM1",
        "aux",
        "x:y",
        "x|y",
        "{}",
        "a b/c d/e f",
    };
    StringBuilder input = string_builder_create(1 << 16, &fixture->arena);
    uint32_t path_count = sizeof(paths) / sizeof(paths[0]);
    for (uint32_t path_index = 0; path_index < path_count; path_index += 1) {
        index_info_append(&input, "100644", blob_id, 0, string_from_c_string(paths[path_index]));
    }
    // A path of every byte value but zero and '/', and one path per byte value.
    uint8_t every_byte[256];
    uint64_t every_byte_size = 0;
    for (uint32_t byte = 1; byte < 256; byte += 1) {
        if (byte == '/') continue;
        every_byte[every_byte_size] = (uint8_t)byte;
        every_byte_size += 1;
        uint8_t single[3] = {'b', '/', (uint8_t)byte};
        if (byte != '.') index_info_append(&input, "100644", blob_id, 0, String{single, 3});
    }
    index_info_append(&input, "100644", blob_id, 0, String{every_byte, every_byte_size});
    git_run_with_input(fixture, repository_path, string_literal("update-index -z --index-info"),
                       string_builder_string(&input));
    uint32_t expected_count = path_count + 253 + 1;
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == expected_count);
    repository_set_index_version(fixture, repository_path, 4);
    CHECK(check_repository(fixture, repository_path, object_id_size, 4) == expected_count);
}

static String repository_read_index_file(IndexFixture *fixture, String repository_path) {
    String file = {};
    test_file_read(repository_index_path(fixture, repository_path), &fixture->arena, &file);
    CHECK(file.data != nullptr);
    return file;
}

// Every extension this git writes without help from outside: the cache tree, resolve-undo records,
// the untracked cache, the file system monitor's state (fed by a script instead of a daemon), and
// for an index with many entries the table of entry offsets and the offset of the extensions.
static void test_extensions(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    String repository_path = repository_create(fixture, init_options);
    repository_add_some_files(fixture, repository_path);
    git_run(fixture, repository_path, string_literal("commit -q -m first"));
    CHECK(index_file_has_extension(repository_read_index_file(fixture, repository_path), "TREE"));
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 6);

    String first_id = repository_write_blob(fixture, repository_path, string_literal("first\n"));
    String second_id = repository_write_blob(fixture, repository_path, string_literal("second\n"));
    StringBuilder input = string_builder_create(4096, &fixture->arena);
    index_info_append(&input, "100644", first_id, 1, string_literal("conflict"));
    index_info_append(&input, "100644", second_id, 2, string_literal("conflict"));
    index_info_append(&input, "100644", first_id, 3, string_literal("conflict"));
    git_run_with_input(fixture, repository_path, string_literal("update-index -z --index-info"),
                       string_builder_string(&input));
    repository_write_file(fixture, repository_path, string_literal("conflict"), string_literal("resolved\n"));
    git_run(fixture, repository_path, string_literal("add conflict"));
    CHECK(index_file_has_extension(repository_read_index_file(fixture, repository_path), "REUC"));
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 7);

    repository_write_file(fixture, repository_path, string_literal("untracked/file"), string_literal("x"));
    git_run(fixture, repository_path, string_literal("update-index --force-untracked-cache"));
    git_run(fixture, repository_path, string_literal("status --porcelain"));
    CHECK(index_file_has_extension(repository_read_index_file(fixture, repository_path), "UNTR"));
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 7);

    // The script answers in version 2 of the protocol: a token, then "/" for "everything may have changed".
    String script_path = path_join(repository_path, string_literal(".git/monitor.sh"), &fixture->arena);
    git_fixture_write_file(&fixture->git, script_path, string_literal("#!/bin/sh\nprintf 'token\\0/\\0'\n"));
    CHECK(chmod(git_fixture_c_path(&fixture->git, script_path, &fixture->arena), 0755) == 0);
    git_run(fixture, repository_path, string_literal("config core.fsmonitor .git/monitor.sh"));
    git_run(fixture, repository_path, string_literal("update-index --fsmonitor"));
    git_run(fixture, repository_path, string_literal("status --porcelain"));
    bool has_monitor_extension = index_file_has_extension(repository_read_index_file(fixture, repository_path), "FSMN");
    if (!has_monitor_extension) printf("note: this git wrote no FSMN extension\n");
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 7);
    repository_set_index_version(fixture, repository_path, 4);
    CHECK(check_repository(fixture, repository_path, object_id_size, 4) == 7);
    git_run(fixture, repository_path, string_literal("config --unset core.fsmonitor"));
}

static void test_sparse_index(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    String repository_path = repository_create(fixture, init_options);
    repository_add_some_files(fixture, repository_path);
    repository_write_file(fixture, repository_path, string_literal("kept/file"), string_literal("kept\n"));
    repository_write_file(fixture, repository_path, string_literal("kept/below/file"), string_literal("kept\n"));
    repository_write_file(fixture, repository_path, string_literal("other/file"), string_literal("other\n"));
    repository_write_file(fixture, repository_path, string_literal("other/below/file"), string_literal("other\n"));
    repository_write_file(fixture, repository_path, string_literal("zebra/a/b/c"), string_literal("zebra\n"));
    git_run(fixture, repository_path, string_literal("add ."));
    git_run(fixture, repository_path, string_literal("commit -q -m first"));
    git_run(fixture, repository_path, string_literal("sparse-checkout init --cone --sparse-index"));
    git_run(fixture, repository_path, string_literal("sparse-checkout set kept"));
    CHECK(index_file_has_extension(repository_read_index_file(fixture, repository_path), "sdir"));

    for (uint32_t version = 2; version <= 4; version += 2) {
        repository_set_index_version(fixture, repository_path, version);
        // The files at the top and below "kept", and one entry each for "other/", "source/" and "zebra/".
        CHECK(check_repository(fixture, repository_path, object_id_size, version == 2 ? 3 : 4) == 3 + 2 + 3);
        GitIndex index = {};
        CHECK(git_index_read(&index, repository_index_path(fixture, repository_path), object_id_size) == GitResult::Ok);
        uint32_t directory_count = 0;
        for (uint32_t entry_index = 0; entry_index < index.entry_count; entry_index += 1) {
            const GitIndexEntry *entry = &index.entries[entry_index];
            bool has_trailing_separator = entry->path.data[entry->path.size - 1] == '/';
            CHECK(has_trailing_separator == (entry->mode == GIT_MODE_DIRECTORY));
            if (has_trailing_separator) {
                CHECK(entry->is_skipped_in_work_tree && entry->stage == 0);
                directory_count += 1;
            }
        }
        CHECK(directory_count == 3);
        CHECK(git_index_find(&index, string_literal("other/"), 0) != INVALID_INDEX);
        CHECK(git_index_find(&index, string_literal("other/file"), 0) == INVALID_INDEX);
        CHECK(git_index_find(&index, string_literal("kept/below/file"), 0) != INVALID_INDEX);
        git_index_destroy(&index);
    }

    // A sparse checkout without a sparse index lists every file, the absent ones marked.
    git_run(fixture, repository_path, string_literal("sparse-checkout init --cone --no-sparse-index"));
    CHECK(!index_file_has_extension(repository_read_index_file(fixture, repository_path), "sdir"));
    CHECK(check_repository(fixture, repository_path, object_id_size, 0) == 11);
}

static void test_split_index(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    String repository_path = repository_create(fixture, init_options);
    repository_add_some_files(fixture, repository_path);
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 6);
    git_run(fixture, repository_path, string_literal("update-index --split-index"));
    CHECK(index_file_has_extension(repository_read_index_file(fixture, repository_path), "link"));
    check_read_fails(repository_index_path(fixture, repository_path), object_id_size, GitResult::UnsupportedFormat);
    repository_write_file(fixture, repository_path, string_literal("later"), string_literal("later\n"));
    git_run(fixture, repository_path, string_literal("add later"));
    check_read_fails(repository_index_path(fixture, repository_path), object_id_size, GitResult::UnsupportedFormat);
    git_run(fixture, repository_path, string_literal("update-index --no-split-index"));
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 7);
}

// index.skipHash makes git write zero bytes in place of the checksum. A git that does not know the
// setting writes the checksum, and the test puts the zero bytes there itself.
static void test_skipped_checksum(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    String repository_path = repository_create(fixture, init_options);
    git_run(fixture, repository_path, string_literal("config index.skipHash true"));
    repository_add_some_files(fixture, repository_path);
    String file = repository_read_index_file(fixture, repository_path);
    if (file.size < object_id_size) return;
    bool is_checksum_zero = true;
    for (uint64_t offset = file.size - object_id_size; offset < file.size; offset += 1)
        is_checksum_zero &= file.data[offset] == 0;
    if (!is_checksum_zero) {
        printf("note: this git does not know index.skipHash\n");
        uint8_t *changed = arena_allocate(&fixture->arena, file.size, 1);
        memcpy(changed, file.data, file.size - object_id_size);
        git_fixture_write_file(&fixture->git, repository_index_path(fixture, repository_path), String{changed, file.size});
    }
    CHECK(check_repository(fixture, repository_path, object_id_size, 2) == 6);

    // Without a checksum only the format itself can tell that a file is damaged.
    uint8_t *damaged = arena_allocate(&fixture->arena, file.size, 1);
    memcpy(damaged, file.data, file.size - object_id_size);
    damaged[0] = 'd';
    String damaged_path = path_join(fixture->git.root_path, string_literal("damaged-index"), &fixture->arena);
    git_fixture_write_file(&fixture->git, damaged_path, String{damaged, file.size});
    check_read_fails(damaged_path, object_id_size, GitResult::Corrupt);
    // A checksum with a single byte that is not zero is a checksum, and a wrong one.
    damaged[0] = 'D';
    damaged[file.size - 1] = 1;
    git_fixture_write_file(&fixture->git, damaged_path, String{damaged, file.size});
    check_read_fails(damaged_path, object_id_size, GitResult::Corrupt);
}

// The checksum of an index file, computed by the test for the files it builds and repairs.
static void index_file_checksum(const uint8_t *data, uint64_t size, uint32_t object_id_size, uint8_t *checksum) {
    if (object_id_size == GIT_SHA1_SIZE) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        CC_SHA1(data, (CC_LONG)size, checksum);
#pragma clang diagnostic pop
    } else {
        CC_SHA256(data, (CC_LONG)size, checksum);
    }
}

static void bytes_append_uint32(StringBuilder *builder, uint32_t value) {
    string_builder_append_byte(builder, (uint8_t)(value >> 24));
    string_builder_append_byte(builder, (uint8_t)(value >> 16));
    string_builder_append_byte(builder, (uint8_t)(value >> 8));
    string_builder_append_byte(builder, (uint8_t)value);
}

static void extension_append(StringBuilder *builder, const char *name, String content) {
    string_builder_append(builder, string_from_c_string(name));
    bytes_append_uint32(builder, (uint32_t)content.size);
    string_builder_append(builder, content);
}

enum struct ChecksumKind : uint8_t {
    Valid,
    Zero,
    Wrong,
};

struct IndexFileOptions {
    uint32_t version;
    uint32_t object_id_size;
    String extensions;       // the bytes between the entries and the checksum
    ChecksumKind checksum_kind;
    bool has_stated_entry_count;
    uint32_t stated_entry_count;   // written in place of the real count when has_stated_entry_count
    String path_before; // version 4: the path the first entry is compressed against, when the entries continue a file
};

// Writes an index file with `entries` in the order given, valid or not, the way the format
// documentation of git describes it (Documentation/gitformat-index.txt).
static String index_file_build(Arena *arena, const ExpectedEntry *entries, uint32_t entry_count,
                               const IndexFileOptions *options) {
    uint64_t capacity = 12 + options->extensions.size + GIT_SHA256_SIZE;
    for (uint32_t entry_index = 0; entry_index < entry_count; entry_index += 1)
        capacity += 96 + entries[entry_index].path.size;
    StringBuilder file = string_builder_create(capacity, arena);
    string_builder_append(&file, string_literal("DIRC"));
    bytes_append_uint32(&file, options->version);
    bytes_append_uint32(&file, options->has_stated_entry_count ? options->stated_entry_count : entry_count);
    String previous_path = options->path_before;
    for (uint32_t entry_index = 0; entry_index < entry_count; entry_index += 1) {
        const ExpectedEntry *entry = &entries[entry_index];
        uint64_t entry_offset = file.size;
        bytes_append_uint32(&file, entry->changed_seconds);
        bytes_append_uint32(&file, entry->changed_nanoseconds);
        bytes_append_uint32(&file, entry->modified_seconds);
        bytes_append_uint32(&file, entry->modified_nanoseconds);
        bytes_append_uint32(&file, entry->device);
        bytes_append_uint32(&file, entry->inode);
        bytes_append_uint32(&file, entry->mode);
        bytes_append_uint32(&file, entry->user_id);
        bytes_append_uint32(&file, entry->group_id);
        bytes_append_uint32(&file, entry->size);
        string_builder_append(&file, String{entry->id, options->object_id_size});
        // A sparse directory entry carries the flag as well, which is how git writes it.
        bool is_skipped = entry->is_skipped_in_work_tree;
        bool is_extended = is_skipped || entry->is_intent_to_add;
        uint32_t flags = (uint32_t)minimum<uint64_t>(entry->path.size, 0xfff) | ((uint32_t)entry->stage << 12) |
                         (is_extended ? 0x4000u : 0u) | (entry->is_assumed_unchanged ? 0x8000u : 0u);
        string_builder_append_byte(&file, (uint8_t)(flags >> 8));
        string_builder_append_byte(&file, (uint8_t)flags);
        if (is_extended) {
            string_builder_append_byte(&file, (uint8_t)((is_skipped ? 0x40 : 0) | (entry->is_intent_to_add ? 0x20 : 0)));
            string_builder_append_byte(&file, 0);
        }
        if (options->version == 4) {
            uint64_t common_size = 0;
            while (common_size < previous_path.size && common_size < entry->path.size &&
                   previous_path.data[common_size] == entry->path.data[common_size]) {
                common_size += 1;
            }
            // Seven bits per byte, most significant first, each byte but the last standing for one more.
            uint64_t removed_size = previous_path.size - common_size;
            uint8_t digits[10];
            uint32_t digit_count = 0;
            digits[digit_count] = (uint8_t)(removed_size & 0x7f);
            digit_count += 1;
            removed_size >>= 7;
            while (removed_size > 0) {
                removed_size -= 1;
                digits[digit_count] = (uint8_t)(0x80 | (removed_size & 0x7f));
                digit_count += 1;
                removed_size >>= 7;
            }
            while (digit_count > 0) {
                digit_count -= 1;
                string_builder_append_byte(&file, digits[digit_count]);
            }
            string_builder_append(&file, string_slice(entry->path, common_size, entry->path.size));
            string_builder_append_byte(&file, 0);
        } else {
            string_builder_append(&file, entry->path);
            string_builder_append_byte(&file, 0);
            while ((file.size - entry_offset) % 8 != 0) string_builder_append_byte(&file, 0);
        }
        previous_path = entry->path;
    }
    string_builder_append(&file, options->extensions);
    uint8_t checksum[GIT_SHA256_SIZE] = {};
    if (options->checksum_kind != ChecksumKind::Zero)
        index_file_checksum(file.data, file.size, options->object_id_size, checksum);
    if (options->checksum_kind == ChecksumKind::Wrong) checksum[options->object_id_size - 1] ^= 0x10;
    string_builder_append(&file, String{checksum, options->object_id_size});
    ASSERT(!file.is_truncated);
    return string_builder_string(&file);
}

static uint32_t random_below(uint64_t *random_state, uint32_t limit) {
    return (uint32_t)(random_next(random_state) % limit);
}

static bool random_chance(uint64_t *random_state, uint32_t percent) {
    return random_below(random_state, 100) < percent;
}

// Random values for everything but the path and the stage. Every bit of a field is used.
static void expected_entry_randomize(ExpectedEntry *entry, uint64_t *random_state) {
    const uint32_t modes[] = {
        GIT_MODE_FILE, GIT_MODE_FILE, GIT_MODE_EXECUTABLE, GIT_MODE_SYMBOLIC_LINK, GIT_MODE_SUBMODULE, 0100664, 0};
    for (uint32_t byte_index = 0; byte_index < GIT_SHA256_SIZE; byte_index += 1)
        entry->id[byte_index] = (uint8_t)random_next(random_state);
    entry->mode = modes[random_below(random_state, sizeof(modes) / sizeof(modes[0]))];
    uint32_t *fields[] = {&entry->size,
                          &entry->modified_seconds,
                          &entry->modified_nanoseconds,
                          &entry->changed_seconds,
                          &entry->changed_nanoseconds,
                          &entry->device,
                          &entry->inode,
                          &entry->user_id,
                          &entry->group_id};
    for (uint32_t field_index = 0; field_index < sizeof(fields) / sizeof(fields[0]); field_index += 1) {
        uint32_t kind = random_below(random_state, 4);
        uint32_t value = (uint32_t)random_next(random_state);
        *fields[field_index] = kind == 0 ? 0 : (kind == 1 ? UINT32_MAX - (value & 3) : (kind == 2 ? value & 0xffff : value));
    }
    entry->is_assumed_unchanged = random_chance(random_state, 20);
    entry->is_skipped_in_work_tree = random_chance(random_state, 20);
    entry->is_intent_to_add = random_chance(random_state, 10);
}

// Random entries in the order of an index: paths of few distinct bytes, so that many share long
// beginnings, some of them longer than 4095 bytes, and some with several stages.
static void expected_entries_generate(uint64_t *random_state, uint32_t path_count, Arena *arena, ExpectedEntry **entries,
                                      uint32_t *entry_count) {
    const uint8_t alphabet[] = {'a', 'b', '/', '.', 0x01, 0xff, ' ', 'a'};
    String *paths = arena_allocate_array<String>(arena, path_count);
    uint32_t *order = arena_allocate_array<uint32_t>(arena, path_count);
    for (uint32_t path_index = 0; path_index < path_count; path_index += 1) {
        uint32_t size_kind = random_below(random_state, 40);
        uint64_t path_size = size_kind == 0 ? 4090 + random_below(random_state, 12)
                                            : 1 + random_below(random_state, size_kind < 4 ? 300 : 12);
        uint8_t *path = arena_allocate(arena, path_size + 1, 1);
        for (uint64_t offset = 0; offset < path_size; offset += 1) {
            uint8_t byte = alphabet[random_below(random_state, sizeof(alphabet))];
            bool is_component_start = offset == 0 || path[offset - 1] == '/';
            // No component is empty, "." or "..": a '.' never starts one, a '/' neither starts nor ends the path.
            if ((byte == '/' || byte == '.') && (is_component_start || offset + 1 == path_size)) byte = 'c';
            path[offset] = byte;
        }
        paths[path_index] = {path, path_size};
        order[path_index] = path_index;
    }
    sort_strings(paths, order, path_count);
    ExpectedEntry *items = arena_allocate_array<ExpectedEntry>(arena, (uint64_t)path_count * 3);
    uint32_t count = 0;
    for (uint32_t path_index = 0; path_index < path_count; path_index += 1) {
        String path = paths[order[path_index]];
        if (path_index > 0 && string_equals(path, paths[order[path_index - 1]])) continue;
        uint32_t stages = random_chance(random_state, 85) ? 0 : 1 + random_below(random_state, 7);
        for (uint32_t stage = stages == 0 ? 0 : 1; stage <= 3; stage += 1) {
            if (stages != 0 && (stages & (1u << (stage - 1))) == 0) continue;
            ExpectedEntry *entry = &items[count];
            count += 1;
            entry->path = path;
            entry->stage = (uint8_t)stage;
            expected_entry_randomize(entry, random_state);
            if (stage == 0) break;
        }
    }
    *entries = items;
    *entry_count = count;
}

// The model: the format read once more in the slowest and most obvious way, one byte at a time.
// It says whether a file is a valid index by the rules of git_index.h and what its entries are; which
// of several faults of a file it reports is its own choice.
struct ModelReader {
    String content; // the file without its checksum
    uint64_t offset;
    bool has_failed;
};

static uint32_t model_read_byte(ModelReader *reader) {
    if (reader->offset >= reader->content.size) {
        reader->has_failed = true;
        return 0;
    }
    reader->offset += 1;
    return reader->content.data[reader->offset - 1];
}

static uint32_t model_read_number(ModelReader *reader, uint32_t byte_count) {
    uint32_t value = 0;
    for (uint32_t byte_index = 0; byte_index < byte_count; byte_index += 1) value = (value << 8) | model_read_byte(reader);
    return value;
}

static bool model_path_is_valid(String path, bool is_directory) {
    if (path.size == 0) return false;
    if (is_directory != (path.data[path.size - 1] == '/')) return false;
    if (is_directory) path.size -= 1;
    uint64_t component_size = 0;
    uint32_t dot_count = 0;
    for (uint64_t offset = 0; offset <= path.size; offset += 1) {
        if (offset == path.size || path.data[offset] == '/') {
            if (component_size == 0) return false;
            if (dot_count == component_size && component_size <= 2) return false;
            component_size = 0;
            dot_count = 0;
        } else {
            component_size += 1;
            if (path.data[offset] == '.') dot_count += 1;
        }
    }
    return true;
}

static GitResult model_index_parse(String file, uint32_t object_id_size, Arena *arena, ExpectedEntry **entries,
                                   uint32_t *entry_count) {
    *entries = nullptr;
    *entry_count = 0;
    if (file.size < 12 + object_id_size) return GitResult::Corrupt;
    ModelReader reader = {String{file.data, file.size - object_id_size}, 0, false};
    if (model_read_number(&reader, 4) != 0x44495243) return GitResult::Corrupt;
    uint32_t version = model_read_number(&reader, 4);
    if (version != 2 && version != 3 && version != 4) return GitResult::UnsupportedFormat;
    uint8_t checksum[GIT_SHA256_SIZE] = {};
    uint8_t zero_bytes[GIT_SHA256_SIZE] = {};
    index_file_checksum(file.data, reader.content.size, object_id_size, checksum);
    const uint8_t *stored_checksum = file.data + reader.content.size;
    if (memcmp(stored_checksum, zero_bytes, object_id_size) != 0 && memcmp(stored_checksum, checksum, object_id_size) != 0) {
        return GitResult::Corrupt;
    }
    uint64_t count = model_read_number(&reader, 4);
    if (count * (44 + object_id_size) > reader.content.size - 12) return GitResult::Corrupt;
    if (count > GIT_INDEX_ENTRY_LIMIT) return GitResult::LimitExceeded;
    ExpectedEntry *items = arena_allocate_array<ExpectedEntry>(arena, count);
    if (items == nullptr) return GitResult::TooLarge;
    uint64_t needed_size = count * sizeof(GitIndexEntry);
    for (uint64_t entry_index = 0; entry_index < count; entry_index += 1) {
        ExpectedEntry *entry = &items[entry_index];
        uint64_t entry_offset = reader.offset;
        entry->changed_seconds = model_read_number(&reader, 4);
        entry->changed_nanoseconds = model_read_number(&reader, 4);
        entry->modified_seconds = model_read_number(&reader, 4);
        entry->modified_nanoseconds = model_read_number(&reader, 4);
        entry->device = model_read_number(&reader, 4);
        entry->inode = model_read_number(&reader, 4);
        entry->mode = model_read_number(&reader, 4);
        entry->user_id = model_read_number(&reader, 4);
        entry->group_id = model_read_number(&reader, 4);
        entry->size = model_read_number(&reader, 4);
        for (uint32_t byte_index = 0; byte_index < object_id_size; byte_index += 1)
            entry->id[byte_index] = (uint8_t)model_read_byte(&reader);
        uint32_t flags = model_read_number(&reader, 2);
        entry->is_assumed_unchanged = (flags & 0x8000) != 0;
        entry->stage = (uint8_t)((flags >> 12) & 3);
        bool is_directory = entry->mode == 040000;
        entry->is_skipped_in_work_tree = is_directory;
        if ((flags & 0x4000) != 0) {
            uint32_t extended_flags = model_read_number(&reader, 2);
            if ((extended_flags & 0x9fff) != 0) return GitResult::Corrupt;
            if ((extended_flags & 0x4000) != 0) entry->is_skipped_in_work_tree = true;
            entry->is_intent_to_add = (extended_flags & 0x2000) != 0;
        }
        uint64_t kept_size = 0;
        if (version == 4) {
            uint32_t byte = model_read_byte(&reader);
            uint64_t removed_size = byte & 0x7f;
            while ((byte & 0x80) != 0 && !reader.has_failed) {
                if (removed_size >= (1ull << 56)) return GitResult::Corrupt;
                byte = model_read_byte(&reader);
                removed_size = ((removed_size + 1) << 7) + (byte & 0x7f);
            }
            String previous_path = entry_index == 0 ? String{} : items[entry_index - 1].path;
            if (removed_size > previous_path.size) return GitResult::Corrupt;
            kept_size = previous_path.size - removed_size;
        }
        uint64_t stored_size = 0;
        while (reader.offset + stored_size < reader.content.size && reader.content.data[reader.offset + stored_size] != 0)
            stored_size += 1;
        needed_size += kept_size + stored_size + 1;
        if (needed_size > GIT_INDEX_ARENA_SIZE) return GitResult::TooLarge;
        uint8_t *path = arena_allocate(arena, kept_size + stored_size + 1, 1);
        if (path == nullptr) return GitResult::TooLarge;
        if (kept_size > 0) memcpy(path, items[entry_index - 1].path.data, kept_size);
        for (uint64_t offset = 0; offset < stored_size; offset += 1)
            path[kept_size + offset] = (uint8_t)model_read_byte(&reader);
        if (model_read_byte(&reader) != 0) return GitResult::Corrupt;
        entry->path = {path, kept_size + stored_size};
        while (version != 4 && (reader.offset - entry_offset) % 8 != 0 && !reader.has_failed) model_read_byte(&reader);
        if (reader.has_failed) return GitResult::Corrupt;

        if ((flags & 0xfff) != minimum<uint64_t>(entry->path.size, 0xfff)) return GitResult::Corrupt;
        if (!model_path_is_valid(entry->path, is_directory)) return GitResult::Corrupt;
        if (entry_index > 0) {
            const ExpectedEntry *previous = &items[entry_index - 1];
            int32_t order = string_compare(previous->path, entry->path);
            if (order > 0) return GitResult::Corrupt;
            if (order == 0 && (previous->stage == 0 || previous->stage >= entry->stage)) return GitResult::Corrupt;
        }
    }
    bool is_sparse = false;
    while (reader.offset < reader.content.size) {
        uint32_t name = model_read_number(&reader, 4);
        uint64_t size = model_read_number(&reader, 4);
        if (reader.has_failed || size > reader.content.size - reader.offset) return GitResult::Corrupt;
        uint32_t first_letter = name >> 24;
        if (name == 0x6c696e6b) {
            if (size < object_id_size) return GitResult::Corrupt;
            if (memcmp(reader.content.data + reader.offset, zero_bytes, object_id_size) != 0)
                return GitResult::UnsupportedFormat;
        } else if (name == 0x73646972) {
            is_sparse = true;
        } else if (first_letter < 'A' || first_letter > 'Z') {
            return GitResult::UnsupportedFormat;
        }
        reader.offset += size;
    }
    for (uint64_t entry_index = 0; entry_index < count && !is_sparse; entry_index += 1) {
        if (items[entry_index].mode == 040000) return GitResult::Corrupt;
    }
    *entries = items;
    *entry_count = (uint32_t)count;
    return GitResult::Ok;
}

// Reads `file` from `path` with git_index_read and checks the result against the model: the same
// verdict, and with it the same entries. Returns the result of git_index_read.
static GitResult check_file_against_model(IndexFixture *fixture, String path, String file, uint32_t object_id_size) {
    uint64_t used_size_before = fixture->arena.used_size;
    git_fixture_write_file(&fixture->git, path, file);
    ExpectedEntry *expected = nullptr;
    uint32_t expected_count = 0;
    GitResult model_result = model_index_parse(file, object_id_size, &fixture->arena, &expected, &expected_count);
    GitIndex index;
    memset(&index, 0x5a, sizeof(index));
    GitResult result = git_index_read(&index, path, object_id_size);
    CHECK((result == GitResult::Ok) == (model_result == GitResult::Ok));
    if (result == GitResult::Ok) {
        if (model_result == GitResult::Ok) check_entries(&index, expected, expected_count, object_id_size);
        if (file.size >= 8) CHECK(index.version == bytes_read_uint32(file.data + 4));
    } else {
        CHECK(index_is_zero_filled(&index));
    }
    git_index_destroy(&index);
    arena_rewind(&fixture->arena, used_size_before);
    return result;
}

// Index files built by the test, read by git, by the model and by git_index_read: all three agree
// with the entries that went in.
static void test_built_files_against_git(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    String repository_path = repository_create(fixture, init_options);
    String index_path = path_join(repository_path, string_literal(".git/index"), &fixture->git.arena);
    uint32_t round_count = memory_is_guarded() ? 6 : 24;
    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(&fixture->arena, 0);
        uint64_t random_state = 0x1d0c + round * 977 + object_id_size;
        ExpectedEntry *entries = nullptr;
        uint32_t entry_count = 0;
        expected_entries_generate(&random_state, round == 0 ? 1 : 20 + random_below(&random_state, 400), &fixture->arena,
                                  &entries, &entry_count);
        StringBuilder extensions = string_builder_create(256, &fixture->arena);
        if (round % 3 == 1) extension_append(&extensions, "ZZZZ", string_literal("an extension nobody knows"));
        if (round % 3 == 2) extension_append(&extensions, "QQQQ", String{});
        IndexFileOptions options = {};
        options.version = 2 + round % 3;
        options.object_id_size = object_id_size;
        options.extensions = string_builder_string(&extensions);
        options.checksum_kind = round % 4 == 3 ? ChecksumKind::Zero : ChecksumKind::Valid;
        String file = index_file_build(&fixture->arena, entries, entry_count, &options);

        GitResult result = check_file_against_model(fixture, index_path, file, object_id_size);
        if (result != GitResult::Ok) fprintf(stderr, "round %u: result %u\n", round, (uint32_t)result);
        CHECK(result == GitResult::Ok);
        GitIndex index = {};
        CHECK(git_index_read(&index, index_path, object_id_size) == GitResult::Ok);
        check_entries(&index, entries, entry_count, object_id_size);
        git_index_destroy(&index);
        CHECK(check_repository(fixture, repository_path, object_id_size, options.version) == entry_count);
    }
}

static ExpectedEntry expected_entry_create(const char *path, uint8_t stage, uint32_t mode) {
    ExpectedEntry entry = {};
    entry.path = string_from_c_string(path);
    entry.stage = stage;
    entry.mode = mode;
    entry.size = 7;
    entry.id[0] = 0xab;
    entry.is_skipped_in_work_tree = mode == GIT_MODE_DIRECTORY;
    return entry;
}

struct EntryOrderCase {
    const char *paths[3];
    uint8_t stages[3];
    uint32_t entry_count;
    bool is_valid;
};

static const EntryOrderCase ENTRY_ORDER_CASES[] = {
    {{"a", "b", "c"}, {0, 0, 0}, 3, true},
    {{"a", "a", "a"}, {1, 2, 3}, 3, true},
    {{"a", "a", "b"}, {1, 3, 0}, 3, true},
    {{"a", "a", "b"}, {2, 3, 2}, 3, true},
    {{"a", "a.", "a/b"}, {0, 0, 0}, 3, true},
    {{"a", "a\x01", "aa"}, {0, 0, 0}, 3, true},
    {{"\x7f", "\x80", "\xff"}, {0, 0, 0}, 3, true},
    {{"A", "a", "~"}, {0, 0, 0}, 3, true},
    {{"...", "..a", ".a"}, {0, 0, 0}, 3, true},
    {{"b", "a"}, {0, 0}, 2, false},
    {{"a", "a"}, {0, 0}, 2, false},
    {{"a", "a"}, {0, 1}, 2, false},
    {{"a", "a"}, {1, 0}, 2, false},
    {{"a", "a"}, {1, 1}, 2, false},
    {{"a", "a"}, {2, 1}, 2, false},
    {{"a", "a"}, {3, 3}, 2, false},
    {{"a", "a", "a"}, {1, 3, 2}, 3, false},
    {{"a/b", "a.", "b"}, {0, 0, 0}, 3, false},
    {{"\x80", "\x7f"}, {0, 0}, 2, false},
    {{"aa", "a"}, {0, 0}, 2, false},
    {{"a", "c", "b"}, {0, 0, 0}, 3, false},
    {{"a", "b", "a"}, {1, 0, 2}, 3, false},
};

static const char *const VALID_PATHS[] = {"a",        "a/b",      "...", ".a",  "a.",   "..a", "a..",
                                          "a/.b/..c", ".../....", " ",   "a b", "\xff", "-"};
static const char *const INVALID_PATHS[] = {"",     "/",   "/a",   "a//b",  "a/",     "//",   ".",     "..",  "./a",
                                            "../a", "a/.", "a/..", "a/./b", "a/../b", "a/b/", "a/b//", "/..", "../.."};

// The result for a file built from `entries`, which is also checked against the model.
static GitResult built_file_result(IndexFixture *fixture, const ExpectedEntry *entries, uint32_t entry_count,
                                   const IndexFileOptions *options) {
    uint64_t used_size_before = fixture->arena.used_size;
    String path = path_join(fixture->git.root_path, string_literal("built-index"), &fixture->arena);
    String file = index_file_build(&fixture->arena, entries, entry_count, options);
    GitResult result = check_file_against_model(fixture, path, file, options->object_id_size);
    arena_rewind(&fixture->arena, used_size_before);
    return result;
}

// What the header promises about order, paths and modes, for every version.
static void test_entry_rules(IndexFixture *fixture, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    for (uint32_t version = 2; version <= 4; version += 1) {
        IndexFileOptions options = {};
        options.version = version;
        options.object_id_size = object_id_size;
        for (uint32_t case_index = 0; case_index < sizeof(ENTRY_ORDER_CASES) / sizeof(ENTRY_ORDER_CASES[0]);
             case_index += 1) {
            const EntryOrderCase *order_case = &ENTRY_ORDER_CASES[case_index];
            ExpectedEntry entries[3];
            for (uint32_t entry_index = 0; entry_index < order_case->entry_count; entry_index += 1) {
                entries[entry_index] =
                    expected_entry_create(order_case->paths[entry_index], order_case->stages[entry_index], GIT_MODE_FILE);
            }
            GitResult result = built_file_result(fixture, entries, order_case->entry_count, &options);
            if (result != (order_case->is_valid ? GitResult::Ok : GitResult::Corrupt))
                fprintf(stderr, "order case %u\n", case_index);
            CHECK(result == (order_case->is_valid ? GitResult::Ok : GitResult::Corrupt));
        }
        for (uint32_t path_index = 0; path_index < sizeof(VALID_PATHS) / sizeof(VALID_PATHS[0]); path_index += 1) {
            ExpectedEntry entry = expected_entry_create(VALID_PATHS[path_index], 0, GIT_MODE_EXECUTABLE);
            CHECK(built_file_result(fixture, &entry, 1, &options) == GitResult::Ok);
            // The same path as a sparse directory entry needs its '/' at the end.
            entry.mode = GIT_MODE_DIRECTORY;
            entry.is_skipped_in_work_tree = true;
            CHECK(built_file_result(fixture, &entry, 1, &options) == GitResult::Corrupt);
            StringBuilder directory_path = string_builder_create(64, &fixture->arena);
            string_builder_append(&directory_path, entry.path);
            string_builder_append_byte(&directory_path, '/');
            entry.path = string_builder_string(&directory_path);
            // And the index has to say that it is a sparse index.
            CHECK(built_file_result(fixture, &entry, 1, &options) == GitResult::Corrupt);
            options.extensions = string_literal("sdir\0\0\0\0");
            CHECK(built_file_result(fixture, &entry, 1, &options) == GitResult::Ok);
            entry.mode = GIT_MODE_FILE;
            CHECK(built_file_result(fixture, &entry, 1, &options) == GitResult::Corrupt);
            options.extensions = {};
        }
        for (uint32_t path_index = 0; path_index < sizeof(INVALID_PATHS) / sizeof(INVALID_PATHS[0]); path_index += 1) {
            ExpectedEntry entries[2] = {expected_entry_create("-", 0, GIT_MODE_FILE),
                                        expected_entry_create(INVALID_PATHS[path_index], 0, GIT_MODE_FILE)};
            // Alone, and behind a valid entry that sorts before it.
            GitResult result = built_file_result(fixture, &entries[1], 1, &options);
            if (result != GitResult::Corrupt) fprintf(stderr, "invalid path %u\n", path_index);
            CHECK(result == GitResult::Corrupt);
            if (entries[1].path.size > 0 && entries[1].path.data[0] != '/') {
                CHECK(built_file_result(fixture, entries, 2, &options) == GitResult::Corrupt);
            }
            // As a sparse directory entry, "a/" and "a/b/" are what a path has to be.
            bool is_valid_directory = string_equals(entries[1].path, string_literal("a/")) ||
                                      string_equals(entries[1].path, string_literal("a/b/"));
            entries[1].mode = GIT_MODE_DIRECTORY;
            options.extensions = string_literal("sdir\0\0\0\0");
            CHECK(built_file_result(fixture, &entries[1], 1, &options) ==
                  (is_valid_directory ? GitResult::Ok : GitResult::Corrupt));
            options.extensions = {};
        }
        // A zero byte inside a path: the path ends there, and the size stored for it says otherwise.
        ExpectedEntry entry = expected_entry_create("a", 0, GIT_MODE_FILE);
        entry.path = string_literal("a\0b");
        CHECK(built_file_result(fixture, &entry, 1, &options) == GitResult::Corrupt);
        // No entries at all is a valid index.
        CHECK(built_file_result(fixture, nullptr, 0, &options) == GitResult::Ok);
    }
}

// Puts the checksum of the bytes before it into the last `object_id_size` bytes of `file`.
static void index_file_repair_checksum(uint8_t *file, uint64_t size, uint32_t object_id_size) {
    if (size >= object_id_size)
        index_file_checksum(file, size - object_id_size, object_id_size, file + size - object_id_size);
}

// The result for `file` after `patch_size` bytes at `offset` were replaced and the checksum repaired.
static GitResult patched_file_result(IndexFixture *fixture, String file, uint64_t offset, const uint8_t *patch,
                                     uint64_t patch_size, uint32_t object_id_size) {
    uint64_t used_size_before = fixture->arena.used_size;
    ASSERT(offset + patch_size <= file.size - object_id_size);
    uint8_t *patched = arena_allocate(&fixture->arena, file.size, 1);
    memcpy(patched, file.data, file.size);
    memcpy(patched + offset, patch, patch_size);
    index_file_repair_checksum(patched, file.size, object_id_size);
    String path = path_join(fixture->git.root_path, string_literal("patched-index"), &fixture->arena);
    GitResult result = check_file_against_model(fixture, path, String{patched, file.size}, object_id_size);
    arena_rewind(&fixture->arena, used_size_before);
    return result;
}

// Faults of the header, of the fields of an entry, of the extensions and of the checksum.
static void test_file_faults(IndexFixture *fixture, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    ExpectedEntry entries[3] = {expected_entry_create("first", 0, GIT_MODE_FILE),
                                expected_entry_create("second/file", 0, GIT_MODE_FILE),
                                expected_entry_create("third", 0, GIT_MODE_FILE)};
    entries[1].is_intent_to_add = true;
    uint64_t flags_offset = 12 + 40 + object_id_size;
    for (uint32_t version = 2; version <= 4; version += 1) {
        IndexFileOptions options = {};
        options.version = version;
        options.object_id_size = object_id_size;
        String file = index_file_build(&fixture->arena, entries, 3, &options);
        CHECK(patched_file_result(fixture, file, 0, nullptr, 0, object_id_size) == GitResult::Ok);

        const uint8_t wrong_signature[4] = {'D', 'I', 'R', 'X'};
        CHECK(patched_file_result(fixture, file, 0, wrong_signature, 4, object_id_size) == GitResult::Corrupt);
        const uint32_t other_versions[] = {0, 1, 5, 6, 0x02000000, 0x00000200, UINT32_MAX};
        for (uint32_t version_index = 0; version_index < sizeof(other_versions) / sizeof(other_versions[0]);
             version_index += 1) {
            uint32_t other_version = other_versions[version_index];
            uint8_t bytes[4] = {(uint8_t)(other_version >> 24), (uint8_t)(other_version >> 16),
                                (uint8_t)(other_version >> 8), (uint8_t)other_version};
            CHECK(patched_file_result(fixture, file, 4, bytes, 4, object_id_size) == GitResult::UnsupportedFormat);
        }
        // More entries than there are, up to more than the file could hold; fewer entries leave bytes
        // of an entry where an extension has to start.
        const uint32_t other_counts[] = {4, 5, 1000, 1u << 22, (1u << 22) + 1, 1u << 31, UINT32_MAX};
        for (uint32_t count_index = 0; count_index < sizeof(other_counts) / sizeof(other_counts[0]); count_index += 1) {
            uint32_t other_count = other_counts[count_index];
            uint8_t bytes[4] = {(uint8_t)(other_count >> 24), (uint8_t)(other_count >> 16), (uint8_t)(other_count >> 8),
                                (uint8_t)other_count};
            CHECK(patched_file_result(fixture, file, 8, bytes, 4, object_id_size) == GitResult::Corrupt);
        }
        const uint8_t fewer_entries[4] = {0, 0, 0, 2};
        CHECK(patched_file_result(fixture, file, 8, fewer_entries, 4, object_id_size) != GitResult::Ok);

        // The size stored for the path of the first entry: "first" has 5 bytes.
        const uint8_t stored_sizes[][2] = {{0, 4}, {0, 6}, {0, 0}, {0x0f, 0xff}, {0x0f, 0xfe}};
        for (uint32_t size_index = 0; size_index < 5; size_index += 1) {
            CHECK(patched_file_result(fixture, file, flags_offset, stored_sizes[size_index], 2, object_id_size) ==
                  GitResult::Corrupt);
        }
        // Extended flags that no version defines, in the entry that has extended flags.
        uint64_t second_entry_offset =
            version == 4 ? 12 + 62 + (object_id_size - 20) + 1 + 6 : 12 + (62 + (object_id_size - 20) + 5 + 8) / 8 * 8;
        uint64_t extended_flags_offset = second_entry_offset + 40 + object_id_size + 2;
        CHECK(file.data[extended_flags_offset] == 0x20 && file.data[extended_flags_offset - 2] == 0x40);
        const uint8_t extended_flags[][2] = {{0x80, 0}, {0x10, 0}, {0x20, 1}, {0x60, 0x80}, {0xff, 0xff}};
        for (uint32_t flags_index = 0; flags_index < 5; flags_index += 1) {
            CHECK(patched_file_result(fixture, file, extended_flags_offset, extended_flags[flags_index], 2,
                                      object_id_size) == GitResult::Corrupt);
        }
        const uint8_t both_flags[2] = {0x60, 0};
        CHECK(patched_file_result(fixture, file, extended_flags_offset, both_flags, 2, object_id_size) == GitResult::Ok);

        if (version == 4) {
            // The path of the first entry cannot drop bytes of a path before it, and neither can the
            // second drop more than the first has.
            uint64_t first_removed_offset = flags_offset + 2;
            const uint8_t one = 1;
            CHECK(file.data[first_removed_offset] == 0);
            CHECK(patched_file_result(fixture, file, first_removed_offset, &one, 1, object_id_size) == GitResult::Corrupt);
            uint64_t second_removed_offset = extended_flags_offset + 2;
            CHECK(file.data[second_removed_offset] == 5);
            const uint8_t six = 6;
            CHECK(patched_file_result(fixture, file, second_removed_offset, &six, 1, object_id_size) == GitResult::Corrupt);
            // A number that never ends, or is larger than any size.
            uint8_t endless[40];
            memset(endless, 0xff, sizeof(endless));
            for (uint64_t size = 1; size <= sizeof(endless); size += 1) {
                CHECK(patched_file_result(fixture, file, first_removed_offset, endless, size, object_id_size) ==
                      GitResult::Corrupt);
            }
        }

        // Extensions.
        // A "link" extension names the shared index of a split index by its id; a zero id names none.
        uint8_t zero_id[GIT_SHA256_SIZE + 4] = {};
        uint8_t shared_id[GIT_SHA256_SIZE + 4] = {};
        shared_id[object_id_size - 1] = 1;
        struct ExtensionCase {
            const char *name;
            String content;
            GitResult result;
        };
        const ExtensionCase extension_cases[] = {
            {"TREE", string_literal("\0-1 0\n"), GitResult::Ok},
            {"REUC", String{}, GitResult::Ok},
            {"UNTR", string_literal("anything"), GitResult::Ok},
            {"FSMN", string_literal("anything"), GitResult::Ok},
            {"EOIE", string_literal("anything"), GitResult::Ok},
            {"IEOT", string_literal("anything"), GitResult::Ok},
            {"ZZZZ", string_literal("unknown but optional"), GitResult::Ok},
            {"A\0\0\0", String{}, GitResult::Ok},
            {"sdir", String{}, GitResult::Ok},
            {"link", String{zero_id, object_id_size}, GitResult::Ok},
            {"link", String{zero_id, object_id_size + 4}, GitResult::Ok},
            {"link", String{shared_id, object_id_size}, GitResult::UnsupportedFormat},
            {"link", String{shared_id, object_id_size + 4}, GitResult::UnsupportedFormat},
            {"link", String{zero_id, object_id_size - 1}, GitResult::Corrupt},
            {"link", String{}, GitResult::Corrupt},
            {"abcd", String{}, GitResult::UnsupportedFormat},
            {"tREE", string_literal("x"), GitResult::UnsupportedFormat},
            {"1234", String{}, GitResult::UnsupportedFormat},
            {"\0\0\0\0", String{}, GitResult::UnsupportedFormat},
            {"[ZZZ", String{}, GitResult::UnsupportedFormat},
            {"@ZZZ", String{}, GitResult::UnsupportedFormat},
        };
        for (uint32_t case_index = 0; case_index < sizeof(extension_cases) / sizeof(extension_cases[0]); case_index += 1) {
            const ExtensionCase *extension_case = &extension_cases[case_index];
            for (uint32_t position = 0; position < 3; position += 1) {
                StringBuilder extensions = string_builder_create(512, &fixture->arena);
                if (position > 0) extension_append(&extensions, "TREE", string_literal("before"));
                string_builder_append(&extensions, String{(const uint8_t *)extension_case->name, 4});
                bytes_append_uint32(&extensions, (uint32_t)extension_case->content.size);
                string_builder_append(&extensions, extension_case->content);
                if (position > 1) extension_append(&extensions, "UNTR", string_literal("behind"));
                options.extensions = string_builder_string(&extensions);
                GitResult result = built_file_result(fixture, entries, 3, &options);
                if (result != extension_case->result)
                    fprintf(stderr, "extension case %u at %u: %u\n", case_index, position, (uint32_t)result);
                CHECK(result == extension_case->result);
            }
        }
        // An extension that says it is longer than the file, and bytes too few for the head of an extension.
        const uint32_t extension_sizes[] = {9, 20, 1000, 1u << 31, UINT32_MAX};
        for (uint32_t size_index = 0; size_index < 5; size_index += 1) {
            StringBuilder extensions = string_builder_create(64, &fixture->arena);
            string_builder_append(&extensions, string_literal("TREE"));
            bytes_append_uint32(&extensions, extension_sizes[size_index]);
            string_builder_append(&extensions, string_literal("12345678"));
            options.extensions = string_builder_string(&extensions);
            CHECK(built_file_result(fixture, entries, 3, &options) == GitResult::Corrupt);
        }
        for (uint64_t junk_size = 1; junk_size < 8; junk_size += 1) {
            options.extensions = String{(const uint8_t *)"TREE\0\0\0", junk_size};
            CHECK(built_file_result(fixture, entries, 3, &options) == GitResult::Corrupt);
        }
        options.extensions = {};

        // The checksum: wrong, absent on purpose, and every way of cutting the file short.
        options.checksum_kind = ChecksumKind::Wrong;
        CHECK(built_file_result(fixture, entries, 3, &options) == GitResult::Corrupt);
        options.checksum_kind = ChecksumKind::Zero;
        CHECK(built_file_result(fixture, entries, 3, &options) == GitResult::Ok);
        String path = path_join(fixture->git.root_path, string_literal("cut-index"), &fixture->arena);
        for (uint64_t size = 0; size < file.size; size += 1) {
            CHECK(check_file_against_model(fixture, path, String{file.data, size}, object_id_size) == GitResult::Corrupt);
            // Cut with the checksum of what is left behind it: wrong unless the cut falls between two parts.
            uint8_t *cut = arena_allocate(&fixture->arena, size + object_id_size, 1);
            memcpy(cut, file.data, size);
            index_file_checksum(cut, size, object_id_size, cut + size);
            GitResult result = check_file_against_model(fixture, path, String{cut, size + object_id_size}, object_id_size);
            CHECK(result == GitResult::Corrupt || size == file.size - object_id_size);
        }
    }
}

// An index of version 4 in which every path keeps the whole path before it and adds `added_size`
// bytes: `entry_count` entries of a few bytes each stand for paths of entry_count^2 / 2 * added_size bytes.
static String expanding_index_file_build(Arena *arena, uint32_t entry_count, uint32_t added_size, uint32_t object_id_size) {
    StringBuilder file = string_builder_create(64 + (uint64_t)entry_count * (64 + object_id_size + added_size), arena);
    string_builder_append(&file, string_literal("DIRC"));
    bytes_append_uint32(&file, 4);
    bytes_append_uint32(&file, entry_count);
    for (uint32_t entry_index = 0; entry_index < entry_count; entry_index += 1) {
        for (uint32_t field_index = 0; field_index < 10; field_index += 1)
            bytes_append_uint32(&file, field_index == 6 ? GIT_MODE_FILE : 0);
        for (uint32_t byte_index = 0; byte_index < object_id_size; byte_index += 1) string_builder_append_byte(&file, 0x11);
        uint64_t path_size = (uint64_t)(entry_index + 1) * added_size;
        uint32_t flags = (uint32_t)minimum<uint64_t>(path_size, 0xfff);
        string_builder_append_byte(&file, (uint8_t)(flags >> 8));
        string_builder_append_byte(&file, (uint8_t)flags);
        string_builder_append_byte(&file, 0);
        for (uint32_t offset = 0; offset < added_size; offset += 1) string_builder_append_byte(&file, 'a');
        string_builder_append_byte(&file, 0);
    }
    uint8_t checksum[GIT_SHA256_SIZE] = {};
    index_file_checksum(file.data, file.size, object_id_size, checksum);
    string_builder_append(&file, String{checksum, object_id_size});
    ASSERT(!file.is_truncated);
    return string_builder_string(&file);
}

static void test_limits(IndexFixture *fixture, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    String path = path_join(fixture->git.root_path, string_literal("limit-index"), &fixture->arena);
    const char *c_path = git_fixture_c_path(&fixture->git, path, &fixture->arena);

    // A file of one byte more than the limit is refused before it is read. Its bytes are never written:
    // the file system keeps a file that was only made longer as a hole.
    StringBuilder header = string_builder_create(12, &fixture->arena);
    string_builder_append(&header, string_literal("DIRC"));
    bytes_append_uint32(&header, 2);
    bytes_append_uint32(&header, GIT_INDEX_ENTRY_LIMIT + 1);
    git_fixture_write_file(&fixture->git, path, string_builder_string(&header));
    CHECK(truncate(c_path, (off_t)(GIT_INDEX_FILE_SIZE_LIMIT + 1)) == 0);
    check_read_fails(path, object_id_size, GitResult::TooLarge);

    // One entry more than the limit, in a file that is long enough to hold as many. The checksum is zero.
    uint64_t entry_size_minimum = 44 + object_id_size;
    CHECK(truncate(c_path, (off_t)(12 + (GIT_INDEX_ENTRY_LIMIT + 1ull) * entry_size_minimum + object_id_size)) == 0);
    check_read_fails(path, object_id_size, GitResult::LimitExceeded);
    // The same count in a file that is one byte too short to hold as many entries.
    CHECK(truncate(c_path, (off_t)(12 + (GIT_INDEX_ENTRY_LIMIT + 1ull) * entry_size_minimum + object_id_size - 1)) == 0);
    check_read_fails(path, object_id_size, GitResult::Corrupt);
    // The limit itself is a count like any other: the entries are looked at, and these are all zero.
    header.size = 8;
    bytes_append_uint32(&header, GIT_INDEX_ENTRY_LIMIT);
    git_fixture_write_file(&fixture->git, path, string_builder_string(&header));
    CHECK(truncate(c_path, (off_t)(12 + (uint64_t)GIT_INDEX_ENTRY_LIMIT * entry_size_minimum + object_id_size)) == 0);
    check_read_fails(path, object_id_size, GitResult::Corrupt);

    // Paths of version 4 that expand to 20 MB are read; paths that expand to 2.4 GB are refused
    // before any memory is taken for them.
    String file = expanding_index_file_build(&fixture->arena, 200, 1000, object_id_size);
    CHECK(check_file_against_model(fixture, path, file, object_id_size) == GitResult::Ok);
    GitIndex index = {};
    CHECK(git_index_read(&index, path, object_id_size) == GitResult::Ok);
    CHECK(index.entry_count == 200 && index.entries[199].path.size == 200000 && index.entries[199].path.data[199999] == 'a');
    CHECK(index.arena.used_size == 200 * sizeof(GitIndexEntry) + 1000ull * 200 * 201 / 2 + 200);
    git_index_destroy(&index);
    file = expanding_index_file_build(&fixture->arena, 2200, 1000, object_id_size);
    git_fixture_write_file(&fixture->git, path, file);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    check_read_fails(path, object_id_size, GitResult::TooLarge);
    printf("version 4 index of %llu bytes whose paths expand to 2.4 GB: refused in %.2f ms\n", (unsigned long long)file.size,
           (double)(time_now_nanoseconds() - start_nanoseconds) / 1e6);

    // Paths that expand to 1.4 GB, which is allowed, in a file whose last entry is not valid: the
    // file is refused before memory for its entries is taken.
    file = expanding_index_file_build(&fixture->arena, 1700, 1000, object_id_size);
    uint8_t *invalid = arena_allocate(&fixture->arena, file.size, 1);
    memcpy(invalid, file.data, file.size);
    uint64_t last_entry_offset = file.size - object_id_size - (40 + object_id_size + 2 + 1 + 1000 + 1);
    CHECK(bytes_read_uint32(invalid + last_entry_offset + 24) == GIT_MODE_FILE);
    invalid[last_entry_offset + 26] = 0x40;
    invalid[last_entry_offset + 27] = 0;
    index_file_repair_checksum(invalid, file.size, object_id_size);
    git_fixture_write_file(&fixture->git, path, String{invalid, file.size});
    uint64_t peak_memory_size_before = process_peak_memory_size();
    check_read_fails(path, object_id_size, GitResult::Corrupt);
    CHECK(process_peak_memory_size() - peak_memory_size_before < (256ull << 20));
    CHECK(unlink(c_path) == 0);
}

struct ReadFaultCase {
    uint64_t size_limit;
    uint32_t fault_call_index;
    uint32_t interrupt_count;
    bool should_fail;
    bool is_file_cut;
    uint64_t cut_size;
    GitResult result;
};

// A read() that is interrupted or returns less than was asked for is continued, one that fails is
// SystemError, and a file that ends before the size fstat() gave is Corrupt.
static void test_reads_with_faults(IndexFixture *fixture, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    uint64_t random_state = 0x4ead + object_id_size;
    ExpectedEntry *entries = nullptr;
    uint32_t entry_count = 0;
    expected_entries_generate(&random_state, 30, &fixture->arena, &entries, &entry_count);
    String path = path_join(fixture->git.root_path, string_literal("fault-index"), &fixture->arena);
    const char *c_path = git_fixture_c_path(&fixture->git, path, &fixture->arena);
    for (uint32_t version = 2; version <= 4; version += 2) {
        IndexFileOptions options = {};
        options.version = version;
        options.object_id_size = object_id_size;
        String file = index_file_build(&fixture->arena, entries, entry_count, &options);
        CHECK(file.size > 1000);
        const ReadFaultCase cases[] = {
            {0, 0, 0, false, false, 0, GitResult::Ok},
            {1, 0, 0, false, false, 0, GitResult::Ok},
            {4096, 0, 1, false, false, 0, GitResult::Ok},
            {100, 3, 5, false, false, 0, GitResult::Ok},
            {0, 0, 0, true, false, 0, GitResult::SystemError},
            {100, 2, 0, true, false, 0, GitResult::SystemError},
            {100, 2, 3, true, false, 0, GitResult::SystemError},
            {file.size - 1, 1, 0, true, false, 0, GitResult::SystemError},
            {0, 0, 0, false, true, 0, GitResult::Corrupt},
            {0, 0, 0, false, true, file.size - 1, GitResult::Corrupt},
            {100, 2, 0, false, true, 250, GitResult::Corrupt},
            {100, 2, 0, false, true, 200, GitResult::Corrupt},
            {100, 2, 0, false, true, 50, GitResult::Corrupt},
            {file.size - 1, 1, 0, false, true, file.size - 1, GitResult::Corrupt},
        };
        for (uint32_t case_index = 0; case_index < sizeof(cases) / sizeof(cases[0]); case_index += 1) {
            const ReadFaultCase *fault_case = &cases[case_index];
            git_fixture_write_file(&fixture->git, path, file);
            GitIndex index;
            memset(&index, 0x5a, sizeof(index));
            test_read_faults = {};
            test_read_faults.size_limit = fault_case->size_limit;
            test_read_faults.fault_call_index = fault_case->fault_call_index;
            test_read_faults.interrupt_count = fault_case->interrupt_count;
            test_read_faults.should_fail = fault_case->should_fail;
            test_read_faults.cut_path = fault_case->is_file_cut ? c_path : nullptr;
            test_read_faults.cut_size = fault_case->cut_size;
            GitResult result = git_index_read(&index, path, object_id_size);
            bool is_fault_reached =
                test_read_faults.call_count >= fault_case->fault_call_index && test_read_faults.interrupt_count == 0;
            test_read_faults = {};
            if (result != fault_case->result)
                fprintf(stderr, "read fault case %u: result %u\n", case_index, (uint32_t)result);
            CHECK(result == fault_case->result && is_fault_reached);
            if (result == GitResult::Ok) {
                check_entries(&index, entries, entry_count, object_id_size);
            } else {
                CHECK(index_is_zero_filled(&index));
            }
            git_index_destroy(&index);
        }
        // An open() that a signal interrupts is repeated.
        git_fixture_write_file(&fixture->git, path, file);
        GitIndex index = {};
        test_open_interrupt_count = 3;
        CHECK(git_index_read(&index, path, object_id_size) == GitResult::Ok && test_open_interrupt_count == 0);
        check_entries(&index, entries, entry_count, object_id_size);
        git_index_destroy(&index);
    }
    CHECK(unlink(c_path) == 0);
}

constexpr uint32_t DAMAGE_BASE_LIMIT = 16;
constexpr uint64_t DAMAGE_FILE_CAPACITY = 1 << 16;

// Damages `file` (at most DAMAGE_FILE_CAPACITY / 2 bytes) into `damaged` in one of the ways a file
// gets damaged, or the way somebody would damage it on purpose, and returns the new size. Most ways
// put a valid checksum behind the result, so that the parser behind the checksum is reached.
static uint64_t index_file_damage(String file, uint32_t object_id_size, uint64_t *random_state, uint8_t *damaged) {
    const uint32_t interesting_numbers[] = {0,       1,          2,          3,          4,
                                            5,       7,          8,          0x7f,       0x80,
                                            0xff,    0x100,      0xffe,      0xfff,      0x1000,
                                            0x4000,  0x8000,     0xffff,     0x10000,    040000,
                                            0100644, 0x7fffffff, 0x80000000, UINT32_MAX, UINT32_MAX - 1};
    const uint8_t interesting_bytes[] = {0, 1, '/', '.', 0x7f, 0x80, 0xff, 'a', 'l', 'T', 0x40, 0x20, 0x0f};
    uint32_t interesting_number_count = sizeof(interesting_numbers) / sizeof(interesting_numbers[0]);
    memcpy(damaged, file.data, file.size);
    uint64_t content_size = file.size - object_id_size;
    bool is_repaired = true;
    uint32_t step_count = 1 + random_below(random_state, 3);
    for (uint32_t step = 0; step < step_count && content_size > 0; step += 1) {
        // Half of the damage goes to the beginning of the file, where one byte decides about much.
        uint64_t offset = random_chance(random_state, 50) ? random_next(random_state) % minimum<uint64_t>(content_size, 160)
                                                          : random_next(random_state) % content_size;
        switch (random_below(random_state, 10)) {
        case 0: content_size = offset; break;
        case 1:
            content_size = offset;
            is_repaired = random_chance(random_state, 50);
            break;
        case 2:
            damaged[offset] ^= (uint8_t)(1u << random_below(random_state, 8));
            is_repaired = false;
            break;
        case 3: damaged[offset] ^= (uint8_t)(1u << random_below(random_state, 8)); break;
        case 4: damaged[offset] = interesting_bytes[random_below(random_state, sizeof(interesting_bytes))]; break;
        case 5: {
            uint32_t number = interesting_numbers[random_below(random_state, interesting_number_count)];
            if (random_chance(random_state, 50)) offset &= ~3ull;
            for (uint32_t byte_index = 0; byte_index < 4 && offset + byte_index < content_size; byte_index += 1) {
                damaged[offset + byte_index] = (uint8_t)(number >> (24 - 8 * byte_index));
            }
            break;
        }
        case 6: {
            uint64_t removed_size = minimum<uint64_t>(1 + random_below(random_state, 16), content_size - offset);
            memmove(damaged + offset, damaged + offset + removed_size, content_size - offset - removed_size);
            content_size -= removed_size;
            break;
        }
        case 7: {
            uint64_t inserted_size = 1 + random_below(random_state, 16);
            memmove(damaged + offset + inserted_size, damaged + offset, content_size - offset);
            for (uint64_t byte_index = 0; byte_index < inserted_size; byte_index += 1) {
                damaged[offset + byte_index] = random_chance(random_state, 50) ? 0 : (uint8_t)random_next(random_state);
            }
            content_size += inserted_size;
            break;
        }
        case 8: {
            uint64_t source_offset = random_next(random_state) % content_size;
            uint64_t copied_size =
                minimum<uint64_t>(1 + random_below(random_state, 80), content_size - maximum(offset, source_offset));
            memmove(damaged + offset, damaged + source_offset, copied_size);
            break;
        }
        default: damaged[offset] = (uint8_t)random_next(random_state); break;
        }
    }
    if (is_repaired) {
        index_file_checksum(damaged, content_size, object_id_size, damaged + content_size);
    } else {
        memmove(damaged + content_size, file.data + file.size - object_id_size, object_id_size);
    }
    if (random_chance(random_state, 3)) memset(damaged + content_size, 0, object_id_size);
    return content_size + object_id_size;
}

// The index files that get damaged: written by git and by the test, of every version, with
// extensions, flags, stages, a sparse directory entry and a path longer than 4095 bytes.
static uint32_t damage_bases_create(IndexFixture *fixture, String init_options, uint32_t object_id_size, Arena *arena,
                                    String *bases) {
    uint32_t base_count = 0;
    String repository_path = repository_create(fixture, init_options);
    repository_add_some_files(fixture, repository_path);
    git_run(fixture, repository_path, string_literal("commit -q -m first"));
    String blob_id = repository_write_blob(fixture, repository_path, string_literal("content\n"));
    StringBuilder input = string_builder_create(8192, &fixture->arena);
    index_info_append(&input, "100644", blob_id, 1, string_literal("conflict"));
    index_info_append(&input, "100644", blob_id, 3, string_literal("conflict"));
    uint8_t long_path[4100];
    memset(long_path, 'z', sizeof(long_path));
    index_info_append(&input, "100644", blob_id, 0, String{long_path, sizeof(long_path)});
    git_run_with_input(fixture, repository_path, string_literal("update-index -z --index-info"),
                       string_builder_string(&input));
    for (uint32_t version = 2; version <= 4; version += 2) {
        repository_set_index_version(fixture, repository_path, version);
        bases[base_count] = string_copy(repository_read_index_file(fixture, repository_path), arena);
        base_count += 1;
    }
    repository_write_file(fixture, repository_path, string_literal("intended"), string_literal("x"));
    git_run(fixture, repository_path, string_literal("add -N intended"));
    git_run(fixture, repository_path, string_literal("update-index --skip-worktree README"));
    for (uint32_t version = 3; version <= 4; version += 1) {
        repository_set_index_version(fixture, repository_path, version);
        bases[base_count] = string_copy(repository_read_index_file(fixture, repository_path), arena);
        base_count += 1;
    }
    for (uint32_t version = 2; version <= 4; version += 1) {
        uint64_t random_state = 0xba5e + version;
        ExpectedEntry *entries = nullptr;
        uint32_t entry_count = 0;
        expected_entries_generate(&random_state, 12, &fixture->arena, &entries, &entry_count);
        StringBuilder extensions = string_builder_create(256, &fixture->arena);
        uint8_t zero_id[GIT_SHA256_SIZE] = {};
        extension_append(&extensions, "TREE", string_literal("some bytes"));
        if (version != 3) extension_append(&extensions, "link", String{zero_id, object_id_size});
        extension_append(&extensions, "sdir", String{});
        IndexFileOptions options = {};
        options.version = version;
        options.object_id_size = object_id_size;
        options.extensions = string_builder_string(&extensions);
        bases[base_count] = string_copy(index_file_build(&fixture->arena, entries, entry_count, &options), arena);
        base_count += 1;
        // Few entries with short paths, one of them a sparse directory: here a damaged byte hits a field more often.
        ExpectedEntry few[4] = {
            expected_entry_create("a", 1, GIT_MODE_FILE), expected_entry_create("a", 2, GIT_MODE_EXECUTABLE),
            expected_entry_create("b/", 0, GIT_MODE_DIRECTORY), expected_entry_create("b0/c", 0, GIT_MODE_FILE)};
        few[3].is_intent_to_add = true;
        options.extensions = string_literal("sdir\0\0\0\0");
        bases[base_count] = string_copy(index_file_build(&fixture->arena, few, 4, &options), arena);
        base_count += 1;
    }
    ASSERT(base_count <= DAMAGE_BASE_LIMIT);
    for (uint32_t base_index = 0; base_index < base_count; base_index += 1) {
        ASSERT(bases[base_index].data != nullptr && bases[base_index].size <= DAMAGE_FILE_CAPACITY / 2);
    }
    return base_count;
}

// Thousands of damaged index files: each is refused, or read as exactly what the model reads from
// it. Of those that are read, a sample goes to git as well, which then lists the same entries.
static void test_damaged_files(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    Arena base_arena = arena_create(4 << 20);
    String bases[DAMAGE_BASE_LIMIT];
    uint32_t base_count = damage_bases_create(fixture, init_options, object_id_size, &base_arena, bases);
    String repository_path = repository_create(fixture, init_options);
    String index_path = path_join(repository_path, string_literal(".git/index"), &fixture->git.arena);
    uint8_t *damaged = arena_allocate(&base_arena, DAMAGE_FILE_CAPACITY, 1);
    ASSERT(damaged != nullptr);

    const uint64_t seed = 0xd4a6ed + object_id_size;
    uint32_t round_count = memory_is_guarded() ? 1500 : 30000;
    uint32_t git_stride = memory_is_guarded() ? 8 : 30;
    uint32_t result_counts[16] = {};
    uint32_t git_listed_count = 0;
    uint32_t git_refused_count = 0;
    uint32_t git_skipped_count = 0;
    uint64_t random_state = seed;
    for (uint32_t round = 0; round < round_count; round += 1) {
        arena_rewind(&fixture->arena, 0);
        uint32_t base_index = random_below(&random_state, base_count);
        uint64_t damaged_size = index_file_damage(bases[base_index], object_id_size, &random_state, damaged);
        uint64_t failure_count_before = test_failure_count;
        GitResult result = check_file_against_model(fixture, index_path, String{damaged, damaged_size}, object_id_size);
        result_counts[(uint32_t)result] += 1;
        if (result == GitResult::Ok && result_counts[(uint32_t)GitResult::Ok] % git_stride == 0) {
            GitIndex index = {};
            CHECK(git_index_read(&index, index_path, object_id_size) == GitResult::Ok);
            // git lists a sparse index as it is only while no entry is unmerged; otherwise it first
            // replaces the sparse directory entries by the files of their trees, which do not exist here.
            bool has_directory = false;
            bool has_unmerged = false;
            for (uint32_t entry_index = 0; entry_index < index.entry_count; entry_index += 1) {
                has_directory |= index.entries[entry_index].mode == GIT_MODE_DIRECTORY;
                has_unmerged |= index.entries[entry_index].stage != 0;
            }
            ExpectedEntry *listed = nullptr;
            uint32_t listed_count = 0;
            if (has_directory && has_unmerged) {
                git_skipped_count += 1;
            } else if (git_list_entries(fixture, repository_path, object_id_size, &listed, &listed_count)) {
                check_entries(&index, listed, listed_count, object_id_size);
                git_listed_count += 1;
            } else {
                git_refused_count += 1;
            }
            git_index_destroy(&index);
        }
        if (test_failure_count != failure_count_before) {
            fprintf(stderr, "damaged file: seed 0x%llx round %u base %u result %u\n", (unsigned long long)seed, round,
                    base_index, (uint32_t)result);
        }
    }
    printf(
        "damaged index files: %u read, %u corrupt, %u unsupported, %u other; git listed %u of the read ones, refused %u, was not asked about %u\n",
        result_counts[(uint32_t)GitResult::Ok], result_counts[(uint32_t)GitResult::Corrupt],
        result_counts[(uint32_t)GitResult::UnsupportedFormat],
        round_count - result_counts[(uint32_t)GitResult::Ok] - result_counts[(uint32_t)GitResult::Corrupt] -
            result_counts[(uint32_t)GitResult::UnsupportedFormat],
        git_listed_count, git_refused_count, git_skipped_count);
    CHECK(result_counts[(uint32_t)GitResult::Ok] > round_count / 20);
    CHECK(result_counts[(uint32_t)GitResult::Corrupt] > round_count / 4);
    CHECK(result_counts[(uint32_t)GitResult::UnsupportedFormat] > 0);
    CHECK(git_listed_count >= 10 && git_refused_count == 0);
    arena_destroy(&base_arena);
}

// The fastest of `run_count` reads of the index at `index_path`, in nanoseconds; the last read stays in `index`.
static TestTimes index_read_measure(String index_path, uint32_t object_id_size, uint32_t run_count, GitIndex *index) {
    TestTimes best = {UINT64_MAX, UINT64_MAX};
    for (uint32_t run = 0; run < run_count; run += 1) {
        git_index_destroy(index);
        TestTimes start = test_times_now();
        GitResult result = git_index_read(index, index_path, object_id_size);
        TestTimes times = test_times_since(start);
        best.clock_nanoseconds = minimum(best.clock_nanoseconds, times.clock_nanoseconds);
        best.thread_nanoseconds = minimum(best.thread_nanoseconds, times.thread_nanoseconds);
        CHECK(result == GitResult::Ok);
    }
    return best;
}

// An index of 100 thousand entries, written by git in versions 2 and 4.
static void test_many_entries(IndexFixture *fixture, String init_options, uint32_t object_id_size) {
    arena_rewind(&fixture->arena, 0);
    constexpr uint32_t ENTRY_COUNT = 100000;
    String repository_path = repository_create(fixture, init_options);
    String blob_id = repository_write_blob(fixture, repository_path, string_literal("content\n"));
    StringBuilder input = string_builder_create((uint64_t)ENTRY_COUNT * 160, &fixture->arena);
    for (uint32_t entry_index = 0; entry_index < ENTRY_COUNT; entry_index += 1) {
        StringBuilder path = string_builder_create(128, &fixture->arena);
        string_builder_append(&path, string_literal("source/component"));
        string_builder_append_uint64(&path, entry_index % 331);
        string_builder_append(&path, string_literal("/module"));
        string_builder_append_uint64(&path, entry_index % 17);
        string_builder_append(&path, string_literal("/implementation_file_"));
        string_builder_append_uint64(&path, entry_index);
        string_builder_append(&path, entry_index % 3 == 0 ? string_literal(".h") : string_literal(".cpp"));
        index_info_append(&input, entry_index % 50 == 0 ? "100755" : "100644", blob_id, 0, string_builder_string(&path));
    }
    CHECK(!input.is_truncated);
    // With a number of threads set, git writes the entries in blocks and adds a table of their offsets
    // (IEOT) and the offset of the extensions (EOIE). In version 4 every block starts with a whole path.
    git_run(fixture, repository_path, string_literal("config index.threads 4"));
    git_run_with_input(fixture, repository_path, string_literal("update-index -z --index-info"),
                       string_builder_string(&input));
    arena_rewind(&fixture->arena, 0);
    for (uint32_t version = 2; version <= 4; version += 2) {
        repository_set_index_version(fixture, repository_path, version);
        CHECK(check_repository(fixture, repository_path, object_id_size, version) == ENTRY_COUNT);
        String file = repository_read_index_file(fixture, repository_path);
        CHECK(index_file_has_extension(file, "IEOT") && index_file_has_extension(file, "EOIE"));
        GitIndex index = {};
        TestTimes times = index_read_measure(repository_index_path(fixture, repository_path), object_id_size, 5, &index);
        uint64_t nanoseconds = times.clock_nanoseconds;
        printf("git_index_read, %u entries, version %u, %u-byte ids: %.2f ms, file %.1f MB, index memory %.1f MB%s%s\n",
               index.entry_count, index.version, object_id_size, (double)nanoseconds / 1e6, (double)file.size / 1e6,
               (double)index.arena.used_size / 1e6, index_file_has_extension(file, "IEOT") ? ", IEOT" : "",
               index_file_has_extension(file, "EOIE") ? ", EOIE" : "");
        // A read that takes 50 times what was measured (5 ms optimized) has turned quadratic.
        CHECK(times.thread_nanoseconds < 2000000000);
        git_index_destroy(&index);
        arena_rewind(&fixture->arena, 0);
    }
}

// The path and the fields of entry `entry_index` of the index that largest_index_file_build writes.
static void largest_index_entry(uint32_t entry_index, StringBuilder *path, ExpectedEntry *entry) {
    path->size = 0;
    string_builder_append(path, string_literal("source/component"));
    string_builder_append_hexadecimal(path, entry_index >> 12, 4);
    string_builder_append(path, string_literal("/module"));
    string_builder_append_hexadecimal(path, (entry_index >> 6) & 63, 2);
    string_builder_append(path, string_literal("/implementation_file_"));
    string_builder_append_hexadecimal(path, entry_index, 7);
    string_builder_append(path, string_literal(".cpp"));
    *entry = {};
    entry->path = string_builder_string(path);
    entry->mode = entry_index % 64 == 0 ? GIT_MODE_EXECUTABLE : GIT_MODE_FILE;
    entry->size = entry_index * 7;
    entry->modified_seconds = 1700000000 + entry_index;
    entry->modified_nanoseconds = entry_index * 211 % 1000000000;
    entry->changed_seconds = 1700000001 + entry_index;
    entry->changed_nanoseconds = entry_index * 223 % 1000000000;
    entry->device = 16777234;
    entry->inode = 5000000 + entry_index;
    entry->user_id = 501;
    entry->group_id = 20;
    entry->is_assumed_unchanged = entry_index % 1000 == 999;
    for (uint32_t byte_index = 0; byte_index < GIT_SHA256_SIZE; byte_index += 1) {
        entry->id[byte_index] = (uint8_t)((entry_index >> (8 * (byte_index % 4))) + byte_index);
    }
}

// As many entries as an index may have, in an index the test writes itself: what git_index_read
// costs at its limit. Not run under Guard Malloc.
static void measure_largest_index(IndexFixture *fixture) {
    arena_rewind(&fixture->arena, 0);
    if (memory_is_guarded()) return;
    constexpr uint32_t ENTRY_COUNT = GIT_INDEX_ENTRY_LIMIT;
    constexpr uint32_t BLOCK_ENTRY_COUNT = 1 << 14;
    String path = path_join(fixture->git.root_path, string_literal("largest-index"), &fixture->git.arena);
    Arena file_arena = arena_create(1ull << 30);
    ExpectedEntry *block = arena_allocate_array<ExpectedEntry>(&fixture->arena, BLOCK_ENTRY_COUNT);
    uint8_t *block_paths = arena_allocate(&fixture->arena, (uint64_t)BLOCK_ENTRY_COUNT * 64, 1);
    for (uint32_t version = 2; version <= 4; version += 2) {
        // Built block by block with the writer that git has read from; the header and the checksum are set afterwards.
        arena_rewind(&file_arena, 0);
        StringBuilder file = string_builder_create(900ull << 20, &file_arena);
        IndexFileOptions options = {};
        options.version = version;
        options.object_id_size = GIT_SHA1_SIZE;
        options.checksum_kind = ChecksumKind::Zero;
        uint8_t path_before[64];
        for (uint32_t first_entry = 0; first_entry < ENTRY_COUNT; first_entry += BLOCK_ENTRY_COUNT) {
            uint64_t used_size_before = fixture->arena.used_size;
            for (uint32_t block_index = 0; block_index < BLOCK_ENTRY_COUNT; block_index += 1) {
                StringBuilder entry_path = {block_paths + (uint64_t)block_index * 64, 0, 64, false};
                largest_index_entry(first_entry + block_index, &entry_path, &block[block_index]);
            }
            String block_file = index_file_build(&fixture->arena, block, BLOCK_ENTRY_COUNT, &options);
            string_builder_append(&file, first_entry == 0 ? string_slice(block_file, 0, 12) : String{});
            string_builder_append(&file, string_slice(block_file, 12, block_file.size - GIT_SHA1_SIZE));
            memcpy(path_before, block[BLOCK_ENTRY_COUNT - 1].path.data, block[BLOCK_ENTRY_COUNT - 1].path.size);
            options.path_before = {path_before, block[BLOCK_ENTRY_COUNT - 1].path.size};
            arena_rewind(&fixture->arena, used_size_before);
        }
        ASSERT(!file.is_truncated);
        file.data[8] = (uint8_t)(ENTRY_COUNT >> 24);
        file.data[9] = (uint8_t)(ENTRY_COUNT >> 16);
        file.data[10] = (uint8_t)(ENTRY_COUNT >> 8);
        file.data[11] = (uint8_t)ENTRY_COUNT;
        uint8_t checksum[GIT_SHA1_SIZE];
        index_file_checksum(file.data, file.size, GIT_SHA1_SIZE, checksum);
        string_builder_append(&file, String{checksum, GIT_SHA1_SIZE});
        git_fixture_write_file(&fixture->git, path, string_builder_string(&file));

        GitIndex index = {};
        TestTimes times = index_read_measure(path, GIT_SHA1_SIZE, 2, &index);
        uint64_t nanoseconds = times.clock_nanoseconds;
        printf("git_index_read, %u entries, version %u: %.0f ms, file %.0f MB, index memory %.0f MB\n", index.entry_count,
               index.version, (double)nanoseconds / 1e6, (double)file.size / 1e6, (double)index.arena.used_size / 1e6);
        CHECK(index.entry_count == ENTRY_COUNT && index.version == version);
        // 50 times what was measured (0.3 s optimized).
        CHECK(times.thread_nanoseconds < 15000000000);
        uint64_t random_state = 0x1a26e57;
        uint8_t sample_path[64];
        for (uint32_t sample = 0; sample < 20000 && index.entry_count == ENTRY_COUNT; sample += 1) {
            uint32_t entry_index = sample < 2 ? sample * (ENTRY_COUNT - 1) : random_below(&random_state, ENTRY_COUNT);
            ExpectedEntry expected;
            StringBuilder entry_path = {sample_path, 0, sizeof(sample_path), false};
            largest_index_entry(entry_index, &entry_path, &expected);
            CHECK(entry_equals_expected(&index.entries[entry_index], &expected, GIT_SHA1_SIZE));
            CHECK(git_index_find(&index, expected.path, 0) == entry_index);
            CHECK(git_index_find(&index, expected.path, 1) == INVALID_INDEX);
        }
        git_index_destroy(&index);

        // One entry more is one too many.
        file.data[11] = 1;
        file.data[8] = (uint8_t)((ENTRY_COUNT + 1) >> 24);
        memset(file.data + file.size - GIT_SHA1_SIZE, 0, GIT_SHA1_SIZE);
        file.size -= GIT_SHA1_SIZE;
        string_builder_append(&file, string_slice(string_builder_string(&file), 12, 12 + 4096));
        file.size += GIT_SHA1_SIZE;
        git_fixture_write_file(&fixture->git, path, String{file.data, file.size});
        check_read_fails(path, GIT_SHA1_SIZE, GitResult::LimitExceeded);
    }
    CHECK(unlink(git_fixture_c_path(&fixture->git, path, &fixture->arena)) == 0);
    arena_destroy(&file_arena);
}

// A file of exactly GIT_INDEX_FILE_SIZE_LIMIT bytes is read: one entry, then an extension that
// takes the rest, which the file system keeps as a hole, and a checksum of zero bytes. Not run under
// Guard Malloc.
static void test_file_size_limit(IndexFixture *fixture) {
    arena_rewind(&fixture->arena, 0);
    if (memory_is_guarded()) return;
    String path = path_join(fixture->git.root_path, string_literal("size-limit-index"), &fixture->arena);
    const char *c_path = git_fixture_c_path(&fixture->git, path, &fixture->arena);
    ExpectedEntry entry = expected_entry_create("only", 0, GIT_MODE_FILE);
    IndexFileOptions options = {};
    options.version = 2;
    options.object_id_size = GIT_SHA1_SIZE;
    String entries_file = index_file_build(&fixture->arena, &entry, 1, &options);
    uint64_t entries_end_offset = entries_file.size - GIT_SHA1_SIZE;
    for (uint32_t extra_size = 0; extra_size < 2; extra_size += 1) {
        uint64_t file_size = GIT_INDEX_FILE_SIZE_LIMIT + extra_size;
        StringBuilder head = string_builder_create(entries_end_offset + 8, &fixture->arena);
        string_builder_append(&head, string_slice(entries_file, 0, entries_end_offset));
        string_builder_append(&head, string_literal("ZZZZ"));
        bytes_append_uint32(&head, (uint32_t)(file_size - entries_end_offset - 8 - GIT_SHA1_SIZE));
        git_fixture_write_file(&fixture->git, path, string_builder_string(&head));
        CHECK(truncate(c_path, (off_t)file_size) == 0);
        if (extra_size == 1) {
            check_read_fails(path, GIT_SHA1_SIZE, GitResult::TooLarge);
            continue;
        }
        GitIndex index = {};
        uint64_t start_nanoseconds = time_now_nanoseconds();
        CHECK(git_index_read(&index, path, GIT_SHA1_SIZE) == GitResult::Ok);
        printf("git_index_read, a file of %llu bytes with one entry: %.0f ms\n", (unsigned long long)file_size,
               (double)(time_now_nanoseconds() - start_nanoseconds) / 1e6);
        check_entries(&index, &entry, 1, GIT_SHA1_SIZE);
        git_index_destroy(&index);
    }
    CHECK(unlink(c_path) == 0);
}

// Entries and paths of exactly GIT_INDEX_ARENA_SIZE bytes are read, and one byte more is refused:
// paths of version 4 that each keep the whole path before them and add one byte, the last one as
// many as are still missing. Not run under Guard Malloc.
static void test_arena_size_limit(IndexFixture *fixture) {
    arena_rewind(&fixture->arena, 0);
    if (memory_is_guarded()) return;
    String path = path_join(fixture->git.root_path, string_literal("arena-limit-index"), &fixture->arena);
    const char *c_path = git_fixture_c_path(&fixture->git, path, &fixture->arena);
    constexpr uint64_t ENTRY_COUNT = 2048;
    constexpr uint64_t FIXED_SIZE =
        ENTRY_COUNT * (sizeof(GitIndexEntry) + 1) + (ENTRY_COUNT - 2) * (ENTRY_COUNT - 1) / 2 + ENTRY_COUNT - 2;
    constexpr uint64_t FIRST_PATH_SIZE = (GIT_INDEX_ARENA_SIZE - FIXED_SIZE - 1) / ENTRY_COUNT;
    constexpr uint64_t LAST_ADDED_SIZE = GIT_INDEX_ARENA_SIZE - FIXED_SIZE - ENTRY_COUNT * FIRST_PATH_SIZE;
    for (uint32_t extra_size = 0; extra_size < 2; extra_size += 1) {
        uint64_t last_path_size = FIRST_PATH_SIZE + ENTRY_COUNT - 2 + LAST_ADDED_SIZE + extra_size;
        StringBuilder file = string_builder_create(64 + ENTRY_COUNT * 64 + last_path_size, &fixture->arena);
        string_builder_append(&file, string_literal("DIRC"));
        bytes_append_uint32(&file, 4);
        bytes_append_uint32(&file, (uint32_t)ENTRY_COUNT);
        for (uint64_t entry_index = 0; entry_index < ENTRY_COUNT; entry_index += 1) {
            for (uint32_t field_index = 0; field_index < 10; field_index += 1) {
                bytes_append_uint32(&file, field_index == 6 ? GIT_MODE_FILE : 0);
            }
            for (uint32_t byte_index = 0; byte_index < GIT_SHA1_SIZE; byte_index += 1) {
                string_builder_append_byte(&file, 0x11);
            }
            string_builder_append_byte(&file, 0x0f);
            string_builder_append_byte(&file, 0xff);
            string_builder_append_byte(&file, 0);
            bool is_last = entry_index == ENTRY_COUNT - 1;
            uint64_t added_size = entry_index == 0 ? FIRST_PATH_SIZE : is_last ? LAST_ADDED_SIZE + extra_size : 1;
            for (uint64_t offset = 0; offset < added_size; offset += 1) {
                string_builder_append_byte(&file, is_last ? 'b' : 'a');
            }
            string_builder_append_byte(&file, 0);
        }
        uint8_t checksum[GIT_SHA256_SIZE] = {};
        index_file_checksum(file.data, file.size, GIT_SHA1_SIZE, checksum);
        string_builder_append(&file, String{checksum, GIT_SHA1_SIZE});
        ASSERT(!file.is_truncated);
        git_fixture_write_file(&fixture->git, path, string_builder_string(&file));
        if (extra_size == 1) {
            check_read_fails(path, GIT_SHA1_SIZE, GitResult::TooLarge);
            continue;
        }
        GitIndex index = {};
        CHECK(git_index_read(&index, path, GIT_SHA1_SIZE) == GitResult::Ok);
        CHECK(index.entry_count == ENTRY_COUNT && index.arena.used_size == GIT_INDEX_ARENA_SIZE);
        if (index.entry_count == ENTRY_COUNT) {
            String last_path = index.entries[ENTRY_COUNT - 1].path;
            CHECK(index.entries[0].path.size == FIRST_PATH_SIZE && last_path.size == last_path_size);
            CHECK(last_path.data[0] == 'a' && last_path.data[last_path_size - LAST_ADDED_SIZE - 1] == 'a');
            CHECK(last_path.data[last_path_size - LAST_ADDED_SIZE] == 'b' && last_path.data[last_path_size - 1] == 'b');
            CHECK(last_path.data[last_path_size] == 0);
            CHECK(git_index_find(&index, last_path, 0) == ENTRY_COUNT - 1);
        }
        git_index_destroy(&index);
    }
    CHECK(unlink(c_path) == 0);
}

struct ObjectFormat {
    String init_options;
    uint32_t object_id_size;
};

int32_t main() {
    IndexFixture fixture = index_fixture_create();
    const ObjectFormat formats[2] = {{String{}, GIT_SHA1_SIZE}, {string_literal("--object-format=sha256"), GIT_SHA256_SIZE}};
    test_missing_file(&fixture);
    for (uint32_t format_index = 0; format_index < 2; format_index += 1) {
        const ObjectFormat *format = &formats[format_index];
        test_versions(&fixture, format->init_options, format->object_id_size);
        test_flags(&fixture, format->init_options, format->object_id_size);
        test_long_paths(&fixture, format->init_options, format->object_id_size);
        test_unusual_paths(&fixture, format->init_options, format->object_id_size);
        test_extensions(&fixture, format->init_options, format->object_id_size);
        test_sparse_index(&fixture, format->init_options, format->object_id_size);
        test_split_index(&fixture, format->init_options, format->object_id_size);
        test_skipped_checksum(&fixture, format->init_options, format->object_id_size);
        test_built_files_against_git(&fixture, format->init_options, format->object_id_size);
        test_entry_rules(&fixture, format->object_id_size);
        test_file_faults(&fixture, format->object_id_size);
        test_limits(&fixture, format->object_id_size);
        test_reads_with_faults(&fixture, format->object_id_size);
        test_damaged_files(&fixture, format->init_options, format->object_id_size);
        test_many_entries(&fixture, format->init_options, format->object_id_size);
    }
    measure_largest_index(&fixture);
    test_file_size_limit(&fixture);
    test_arena_size_limit(&fixture);
    index_fixture_destroy(&fixture);
    return test_finish("git_index");
}
