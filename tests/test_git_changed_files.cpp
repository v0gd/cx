#include "git/git_changed_files.h"

#include <cerrno>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "git/git_file.h"
#include "git/git_index.h"
#include "test_git_fixture.h"

// The list of changed files against the git program. Every fixture is a repository below a
// directory of test_directory_create; the expected list is put together from what git prints for it
// (`git diff --name-status <base>`, `git ls-files --others`, `git ls-files -u`), mapped to the rules
// of git_changed_files.h where they differ from git on purpose.

constexpr uint64_t ORACLE_OUTPUT_CAPACITY = 64ull << 20;
constexpr uint64_t FILE_LIMIT_NONE = UINT64_MAX;

struct Fixture {
    Arena arena;           // what lives as long as the fixture
    Arena scratch;         // rewound by every check
    String root_path;
    String work_tree_path;
};

static Fixture fixture_create() {
    Fixture fixture = {};
    fixture.arena = arena_create(64ull << 20);
    fixture.scratch = arena_create(2ull << 30);
    fixture.root_path = test_directory_create(&fixture.arena);
    String home_path = path_join(fixture.root_path, string_literal("home"), &fixture.arena);
    mkdir((const char *)home_path.data, 0755);
    test_git_environment_set(home_path);
    // The oracle must not refresh the index behind the back of the code under test: `git status` is
    // kept from it here, and `git diff` is given a copy of the index with the time of the index,
    // by which git tells whether a file may have changed unseen.
    setenv("GIT_OPTIONAL_LOCKS", "0", 1);
    fixture.work_tree_path = path_join(fixture.root_path, string_literal("work"), &fixture.arena);
    test_git_run(&fixture.arena, fixture.root_path, "git init -q -b main work");
    test_git_run(&fixture.arena, fixture.work_tree_path, "git config core.filemode false");
    return fixture;
}

static void fixture_destroy(Fixture *fixture) {
    test_directory_remove(fixture->root_path);
    arena_destroy(&fixture->scratch);
    arena_destroy(&fixture->arena);
    *fixture = {};
}

// A path below the work tree as a C string; the test stops when it would leave the fixture.
static const char *work_path(Fixture *fixture, String relative_path) {
    ASSERT(relative_path.size > 0 && relative_path.data[0] != '/' &&
           string_find(relative_path, string_literal(".."), 0) == INVALID_OFFSET);
    String path = path_join(fixture->work_tree_path, relative_path, &fixture->scratch);
    ASSERT(path.data != nullptr);
    return (const char *)path.data;
}

static const char *work_path(Fixture *fixture, const char *relative_path) {
    return work_path(fixture, string_from_c_string(relative_path));
}

static void work_create_parents(Fixture *fixture, String relative_path) {
    for (uint64_t offset = 1; offset < relative_path.size; offset += 1) {
        if (relative_path.data[offset] == '/') mkdir(work_path(fixture, string_slice(relative_path, 0, offset)), 0755);
    }
}

static void work_write(Fixture *fixture, String relative_path, String content) {
    work_create_parents(fixture, relative_path);
    CHECK(test_file_write(string_from_c_string(work_path(fixture, relative_path)), content));
}

static void work_write(Fixture *fixture, const char *relative_path, const char *content) {
    work_write(fixture, string_from_c_string(relative_path), string_from_c_string(content));
}

static void work_remove(Fixture *fixture, const char *relative_path) {
    unlink(work_path(fixture, relative_path));
}

__attribute__((format(printf, 2, 3))) static String git(Fixture *fixture, const char *format, ...) {
    char command[TEST_GIT_COMMAND_SIZE_LIMIT];
    va_list arguments;
    va_start(arguments, format);
    int32_t size = vsnprintf(command, sizeof(command), format, arguments);
    va_end(arguments);
    ASSERT(size >= 0 && (uint64_t)size < sizeof(command));
    return test_git_run(&fixture->scratch, fixture->work_tree_path, "git %s", command);
}

// Sets both times of a file to `seconds_ago` before now.
static void work_set_times(Fixture *fixture, const char *relative_path, int64_t seconds_ago) {
    struct timeval now = {};
    gettimeofday(&now, nullptr);
    struct timeval times[2] = {{now.tv_sec - seconds_ago, 0}, {now.tv_sec - seconds_ago, 0}};
    CHECK(lutimes(work_path(fixture, relative_path), times) == 0);
}

struct Run {
    GitRepository repository;
    GitChangedFilesRequest request;
    GitTreeFile *base_files;
    uint32_t base_file_count;
    GitResult result;
};

// Opens the repository and lists the files of the base `revision` (null: no base commit).
static void run_open(Fixture *fixture, const char *revision, Run *run) {
    *run = {};
    CHECK(git_repository_open(&run->repository, fixture->work_tree_path) == GitResult::Ok);
    if (revision != nullptr) {
        GitObjectId commit_id =
            test_git_rev_parse(&fixture->scratch, fixture->work_tree_path, run->repository.object_id_size, revision);
        GitCommit commit = {};
        CHECK(git_commit_read(&run->repository, commit_id, &fixture->scratch, &commit) == GitResult::Ok);
        CHECK(git_tree_list_files(&run->repository, commit.tree_id, &fixture->scratch, &run->base_files,
                                  &run->base_file_count, nullptr) == GitResult::Ok);
    }
    run->request.base_files = run->base_files;
    run->request.base_file_count = run->base_file_count;
    run->request.hashed_file_size_limit = FILE_LIMIT_NONE;
    run->request.hashed_size_limit = FILE_LIMIT_NONE;
}

static void run_list(Run *run, GitChangedFiles *changed_files) {
    run->result = git_changed_files_list(&run->repository, &run->request, changed_files, nullptr);
}

static void run_close(Run *run) {
    git_repository_close(&run->repository);
}

static const char *change_kind_name(GitChangeKind kind) {
    switch (kind) {
    case GitChangeKind::Added: return "Added";
    case GitChangeKind::Untracked: return "Untracked";
    case GitChangeKind::Modified: return "Modified";
    case GitChangeKind::Removed: return "Removed";
    case GitChangeKind::Conflicted: return "Conflicted";
    }
    return "?";
}

static void changed_files_print(const GitChangedFiles *changed_files) {
    for (uint32_t item_index = 0; item_index < changed_files->count && item_index < 200; item_index += 1) {
        const GitChangedFile *item = &changed_files->items[item_index];
        fprintf(stderr, "    %-10s %.*s%s%s\n", change_kind_name(item->kind), (int)item->path.size,
                (const char *)item->path.data, item->is_directory ? " (directory)" : "",
                item->is_unverified ? " (unverified)" : "");
    }
}

// What every list must hold whatever the work tree: ascending paths and consistent members.
static void changed_files_check_invariants(const GitChangedFiles *changed_files, const Run *run) {
    bool is_consistent = true;
    for (uint32_t item_index = 0; item_index < changed_files->count; item_index += 1) {
        const GitChangedFile *item = &changed_files->items[item_index];
        if (item_index > 0 && string_compare(changed_files->items[item_index - 1].path, item->path) >= 0)
            is_consistent = false;
        if (item->path.size == 0 || item->path.data[item->path.size] != 0) is_consistent = false;
        if (item->is_directory != (item->path.data[item->path.size - 1] == '/')) is_consistent = false;
        if (item->is_directory && item->kind != GitChangeKind::Untracked) is_consistent = false;
        if (item->is_unverified && item->kind != GitChangeKind::Modified) is_consistent = false;
        uint32_t base_file_index = git_tree_files_find(run->base_files, run->base_file_count, item->path);
        if (item->base_file_index != base_file_index) is_consistent = false;
        bool needs_base_file = item->kind == GitChangeKind::Modified || item->kind == GitChangeKind::Removed;
        bool forbids_base_file = item->kind == GitChangeKind::Added || item->kind == GitChangeKind::Untracked;
        if ((needs_base_file && base_file_index == INVALID_INDEX) ||
            (forbids_base_file && base_file_index != INVALID_INDEX)) {
            is_consistent = false;
        }
    }
    CHECK(is_consistent);
    if (!is_consistent) changed_files_print(changed_files);
}

// Compares a list with items written as "<letter> <path>" lines: A, U (untracked), M, R (removed),
// C (conflicted), D (untracked directory), V (modified, unverified).
static void changed_files_check(const GitChangedFiles *changed_files, const Run *run, const char *expected_lines,
                                int32_t line) {
    Arena arena = arena_create(1 << 20);
    StringBuilder actual = string_builder_create((1 << 20) - 64, &arena);
    for (uint32_t item_index = 0; item_index < changed_files->count; item_index += 1) {
        const GitChangedFile *item = &changed_files->items[item_index];
        uint8_t letter = '?';
        if (item->kind == GitChangeKind::Added) letter = 'A';
        if (item->kind == GitChangeKind::Untracked) letter = item->is_directory ? 'D' : 'U';
        if (item->kind == GitChangeKind::Modified) letter = item->is_unverified ? 'V' : 'M';
        if (item->kind == GitChangeKind::Removed) letter = 'R';
        if (item->kind == GitChangeKind::Conflicted) letter = 'C';
        string_builder_append_byte(&actual, letter);
        string_builder_append_byte(&actual, ' ');
        string_builder_append(&actual, item->path);
        string_builder_append_byte(&actual, '\n');
    }
    bool is_expected =
        run->result == GitResult::Ok && string_equals(string_builder_string(&actual), string_from_c_string(expected_lines));
    test_check_count += 1;
    if (!is_expected) {
        test_report_failure("changed files as expected", __FILE__, line);
        fprintf(stderr, "  result %d, expected:\n%s  actual:\n%.*s", (int)run->result, expected_lines, (int)actual.size,
                (const char *)actual.data);
    }
    if (run->result == GitResult::Ok) changed_files_check_invariants(changed_files, run);
    arena_destroy(&arena);
}

#define CHECK_LIST(changed_files, run, expected_lines) changed_files_check(changed_files, run, expected_lines, __LINE__)

struct OracleIndexEntry {
    String path;
    GitObjectId id;
    uint32_t mode;
    uint8_t stage;
    uint8_t tag;   // of `git ls-files -v`: lowercase for assume-unchanged, 'S' or 's' for skip-worktree
};

// git takes an entry that is assumed unchanged or skipped in the work tree as its index entry.
static bool oracle_tag_is_unexamined(uint8_t tag) {
    return (tag >= 'a' && tag <= 'z') || tag == 'S';
}

struct OracleBaseFile {
    String path;
    GitObjectId id;
    uint32_t mode;
};

struct ExpectedItem {
    String path;
    GitChangeKind kind;
    bool is_directory;
};

struct Oracle {
    Fixture *fixture;
    OracleIndexEntry *index_entries;
    uint32_t index_entry_count;
    OracleBaseFile *base_files;
    uint32_t base_file_count;
    ExpectedItem *items;   // ascending by path
    uint32_t item_count;
    uint32_t item_capacity;
};

static const uint8_t ORACLE_SECTION_MARK[] = {1, 2, 3, 0};

// The next zero-terminated field of `text` from `*offset` on; false at the end.
static bool oracle_next_field(String text, uint64_t *offset, String *field) {
    if (*offset >= text.size) return false;
    uint64_t end_offset = string_find_byte(text, 0, *offset);
    if (end_offset == INVALID_OFFSET) end_offset = text.size;
    *field = string_slice(text, *offset, end_offset);
    *offset = end_offset + 1;
    return true;
}

static uint32_t oracle_count_fields(String text) {
    uint32_t count = 0;
    for (uint64_t offset = 0; offset < text.size; offset += 1) count += text.data[offset] == 0 ? 1 : 0;
    return count;
}

static uint32_t oracle_parse_mode(String digits) {
    uint32_t mode = 0;
    for (uint64_t offset = 0; offset < digits.size; offset += 1) mode = mode * 8 + (uint32_t)(digits.data[offset] - '0');
    return mode;
}

static const OracleIndexEntry *oracle_find_index_entry(const Oracle *oracle, String path) {
    uint32_t first_entry = 0;
    uint32_t end_entry = oracle->index_entry_count;
    while (first_entry < end_entry) {
        uint32_t middle_entry = first_entry + (end_entry - first_entry) / 2;
        if (string_compare(oracle->index_entries[middle_entry].path, path) < 0) {
            first_entry = middle_entry + 1;
        } else {
            end_entry = middle_entry;
        }
    }
    if (first_entry == oracle->index_entry_count || !string_equals(oracle->index_entries[first_entry].path, path))
        return nullptr;
    return &oracle->index_entries[first_entry];
}

static const OracleBaseFile *oracle_find_base_file(const Oracle *oracle, String path) {
    uint32_t first_file = 0;
    uint32_t end_file = oracle->base_file_count;
    while (first_file < end_file) {
        uint32_t middle_file = first_file + (end_file - first_file) / 2;
        if (string_compare(oracle->base_files[middle_file].path, path) < 0) {
            first_file = middle_file + 1;
        } else {
            end_file = middle_file;
        }
    }
    if (first_file == oracle->base_file_count || !string_equals(oracle->base_files[first_file].path, path)) return nullptr;
    return &oracle->base_files[first_file];
}

// Whether the index or the base holds a path below the directory whose path with its '/' is `prefix`.
static bool oracle_tracks_below(const Oracle *oracle, String prefix) {
    for (uint32_t entry_index = 0; entry_index < oracle->index_entry_count; entry_index += 1) {
        if (string_starts_with(oracle->index_entries[entry_index].path, prefix)) return true;
    }
    for (uint32_t file_index = 0; file_index < oracle->base_file_count; file_index += 1) {
        if (string_starts_with(oracle->base_files[file_index].path, prefix)) return true;
    }
    return false;
}

// Whether a directory above `path` is a submodule of the index.
static bool oracle_is_below_submodule(const Oracle *oracle, String path) {
    for (uint64_t offset = string_find_byte(path, '/', 0); offset != INVALID_OFFSET;
         offset = string_find_byte(path, '/', offset + 1)) {
        const OracleIndexEntry *entry = oracle_find_index_entry(oracle, string_slice(path, 0, offset));
        if (entry != nullptr && (entry->mode & GIT_MODE_KIND_MASK) == GIT_MODE_SUBMODULE) return true;
    }
    return false;
}

// Rule 7: whether a directory above `path` holds a ".git" entry, so that the walk does not enter it.
static bool model_is_below_git_holder(Fixture *fixture, String path) {
    struct stat status;
    for (uint64_t offset = string_find_byte(path, '/', 0); offset != INVALID_OFFSET && offset + 1 < path.size;
         offset = string_find_byte(path, '/', offset + 1)) {
        String git_path = path_join(string_slice(path, 0, offset), string_literal(".git"), &fixture->scratch);
        if (lstat(work_path(fixture, git_path), &status) == 0) return true;
    }
    return false;
}

static void oracle_expect(Oracle *oracle, String path, GitChangeKind kind, bool is_directory) {
    // git looks at the tracked files below a directory with a ".git" entry; the walk does not.
    if (!oracle_is_below_submodule(oracle, path) && model_is_below_git_holder(oracle->fixture, path)) return;
    if (is_directory && oracle_tracks_below(oracle, path)) return;
    ASSERT(oracle->item_count < oracle->item_capacity);
    oracle->items[oracle->item_count] = {path, kind, is_directory};
    oracle->item_count += 1;
}

enum struct ModelKind : uint8_t {
    None,
    File,
    SymbolicLink,
    Directory,
    Other,
};

// What is at a path of the work tree when no symbolic link on the way is followed.
static ModelKind model_disk_kind(Fixture *fixture, String relative_path) {
    struct stat status;
    for (uint64_t offset = 1; offset < relative_path.size; offset += 1) {
        if (relative_path.data[offset] != '/') continue;
        if (lstat(work_path(fixture, string_slice(relative_path, 0, offset)), &status) != 0 || !S_ISDIR(status.st_mode)) {
            return ModelKind::None;
        }
    }
    if (lstat(work_path(fixture, relative_path), &status) != 0) return ModelKind::None;
    if (S_ISREG(status.st_mode)) return ModelKind::File;
    if (S_ISLNK(status.st_mode)) return ModelKind::SymbolicLink;
    if (S_ISDIR(status.st_mode)) return ModelKind::Directory;
    return ModelKind::Other;
}

// The object ids git gives the content of a work tree file as it is and with "\r\n" read as "\n"
// (zero when it holds none). A symbolic link is hashed as the path it holds.
static void model_hash_file(Fixture *fixture, String relative_path, ModelKind kind, uint32_t object_id_size, GitObjectId *id,
                            GitObjectId *converted_id) {
    Arena *arena = &fixture->scratch;
    String content = {};
    if (kind == ModelKind::SymbolicLink) {
        uint8_t *target = arena_allocate(arena, 8192, 1);
        ssize_t size = readlink(work_path(fixture, relative_path), (char *)target, 8192);
        ASSERT(size >= 0);
        content = {target, (uint64_t)size};
    } else {
        test_file_read(string_from_c_string(work_path(fixture, relative_path)), arena, &content);
        ASSERT(content.data != nullptr);
    }
    uint8_t *converted = arena_allocate(arena, content.size + 1, 1);
    uint64_t converted_size = 0;
    for (uint64_t offset = 0; offset < content.size; offset += 1) {
        bool is_dropped = kind == ModelKind::File && content.data[offset] == '\r' && offset + 1 < content.size &&
                          content.data[offset + 1] == '\n';
        if (!is_dropped) converted[converted_size++] = content.data[offset];
    }
    String raw_path = path_join(fixture->root_path, string_literal("model-raw"), arena);
    String converted_path = path_join(fixture->root_path, string_literal("model-converted"), arena);
    CHECK(test_file_write(raw_path, content));
    CHECK(test_file_write(converted_path, String{converted, converted_size}));
    String ids =
        test_git_run(arena, fixture->work_tree_path, "git hash-object --no-filters -- ../model-raw ../model-converted");
    uint64_t digit_count = 2 * (uint64_t)object_id_size;
    ASSERT(ids.size == 2 * digit_count + 1);
    *id = test_git_id(string_slice(ids, 0, digit_count), object_id_size);
    *converted_id = {};
    if (converted_size != content.size)
        *converted_id = test_git_id(string_slice(ids, digit_count + 1, ids.size), object_id_size);
}

static bool model_kind_is_base_kind(ModelKind kind, uint32_t base_mode) {
    return (kind == ModelKind::File && (base_mode & GIT_MODE_KIND_MASK) == (GIT_MODE_FILE & GIT_MODE_KIND_MASK)) ||
           (kind == ModelKind::SymbolicLink && (base_mode & GIT_MODE_KIND_MASK) == GIT_MODE_SYMBOLIC_LINK);
}

static bool model_file_holds_pair(Fixture *fixture, String relative_path) {
    String content = {};
    test_file_read(string_from_c_string(work_path(fixture, relative_path)), &fixture->scratch, &content);
    return string_find(content, string_literal("\r\n"), 0) != INVALID_OFFSET;
}

// Whether the content of a work tree file is the content of the base file by rule 4.
static bool model_file_has_base_content(Fixture *fixture, const Oracle *oracle, String path, ModelKind kind,
                                        uint32_t object_id_size) {
    const OracleBaseFile *base_file = oracle_find_base_file(oracle, path);
    const OracleIndexEntry *entry = oracle_find_index_entry(oracle, path);
    GitObjectId id = {};
    GitObjectId converted_id = {};
    model_hash_file(fixture, path, kind, object_id_size, &id, &converted_id);
    if (git_object_id_equals(id, base_file->id)) return true;
    if (entry != nullptr && git_object_id_equals(id, entry->id)) return false;
    return !git_object_id_is_zero(converted_id) && git_object_id_equals(converted_id, base_file->id);
}

// Builds the expected list for the work tree as it is, in the fixture's scratch. `revision` is the
// base; null stands for no base commit.
static void oracle_build(Fixture *fixture, const char *revision, uint32_t object_id_size, Oracle *oracle) {
    Arena *arena = &fixture->scratch;
    *oracle = {};
    oracle->fixture = fixture;
    char command[TEST_GIT_COMMAND_SIZE_LIMIT];
    snprintf(command, sizeof(command),
             "base=%s%s%s; mark() { printf '\\001\\002\\003'; }; git ls-files -z --stage; mark; git ls-files -z -v; mark;"
             " git ls-tree -r -z $base; mark; rm -f ../oracle-index; cp -p .git/index ../oracle-index;"
             " GIT_INDEX_FILE=\"$PWD/../oracle-index\" git diff --name-status --no-renames -z $base; mark;"
             " git ls-files -z --others --exclude-standard",
             revision != nullptr ? "'" : "", revision != nullptr ? revision : "$(git hash-object -t tree /dev/null)",
             revision != nullptr ? "'" : "");
    String output = {};
    int32_t status =
        test_git_command_run(arena, fixture->work_tree_path, string_from_c_string(command), ORACLE_OUTPUT_CAPACITY, &output);
    CHECK(status == 0);
    String sections[5] = {};
    uint64_t section_start = 0;
    for (uint32_t section_index = 0; section_index < 5; section_index += 1) {
        uint64_t section_end = string_find(output, string_from_c_string((const char *)ORACLE_SECTION_MARK), section_start);
        if (section_end == INVALID_OFFSET) section_end = output.size;
        sections[section_index] = string_slice(output, section_start, section_end);
        section_start = minimum(section_end + 3, output.size);
    }

    uint64_t digit_count = 2 * (uint64_t)object_id_size;
    oracle->index_entries = arena_allocate_array<OracleIndexEntry>(arena, oracle_count_fields(sections[0]) + 1);
    oracle->base_files = arena_allocate_array<OracleBaseFile>(arena, oracle_count_fields(sections[2]) + 1);
    oracle->item_capacity =
        oracle_count_fields(sections[0]) + oracle_count_fields(sections[2]) + oracle_count_fields(sections[4]) + 1;
    oracle->items = arena_allocate_array<ExpectedItem>(arena, oracle->item_capacity);
    ASSERT(oracle->index_entries != nullptr && oracle->base_files != nullptr && oracle->items != nullptr);
    String field = {};
    for (uint64_t offset = 0; oracle_next_field(sections[0], &offset, &field);) {
        OracleIndexEntry *entry = &oracle->index_entries[oracle->index_entry_count++];
        ASSERT(field.size > 6 + 1 + digit_count + 3);
        entry->mode = oracle_parse_mode(string_slice(field, 0, 6));
        entry->id = test_git_id(string_slice(field, 7, 7 + digit_count), object_id_size);
        entry->stage = (uint8_t)(field.data[8 + digit_count] - '0');
        entry->path = string_slice(field, 10 + digit_count, field.size);
    }
    uint32_t tag_count = 0;
    for (uint64_t offset = 0; oracle_next_field(sections[1], &offset, &field) && tag_count < oracle->index_entry_count;) {
        CHECK(string_equals(string_slice(field, 2, field.size), oracle->index_entries[tag_count].path));
        oracle->index_entries[tag_count++].tag = field.data[0];
    }
    CHECK(tag_count == oracle->index_entry_count);
    for (uint64_t offset = 0; oracle_next_field(sections[2], &offset, &field);) {
        OracleBaseFile *base_file = &oracle->base_files[oracle->base_file_count++];
        uint64_t tab_offset = string_find_byte(field, '\t', 0);
        ASSERT(tab_offset != INVALID_OFFSET && tab_offset > digit_count);
        base_file->mode = oracle_parse_mode(string_slice(field, 0, 6));
        base_file->id = test_git_id(string_slice(field, tab_offset - digit_count, tab_offset), object_id_size);
        base_file->path = string_slice(field, tab_offset + 1, field.size);
    }

    for (uint32_t entry_index = 0; entry_index < oracle->index_entry_count; entry_index += 1) {
        const OracleIndexEntry *entry = &oracle->index_entries[entry_index];
        if (entry->stage == 0) continue;
        if (oracle->item_count > 0 && string_equals(oracle->items[oracle->item_count - 1].path, entry->path)) continue;
        oracle_expect(oracle, entry->path, GitChangeKind::Conflicted, false);
    }
    String status_field = {};
    for (uint64_t offset = 0;
         oracle_next_field(sections[3], &offset, &status_field) && oracle_next_field(sections[3], &offset, &field);) {
        const OracleIndexEntry *entry = oracle_find_index_entry(oracle, field);
        const OracleBaseFile *base_file = oracle_find_base_file(oracle, field);
        if (entry != nullptr && entry->stage != 0) continue;
        if (entry != nullptr && (entry->mode & GIT_MODE_KIND_MASK) == GIT_MODE_SUBMODULE) continue;
        if (base_file != nullptr && (base_file->mode & GIT_MODE_KIND_MASK) == GIT_MODE_SUBMODULE) continue;
        bool is_assumed_unchanged = entry != nullptr && oracle_tag_is_unexamined(entry->tag);
        uint8_t letter = status_field.data[0];
        ModelKind kind = model_disk_kind(fixture, field);
        if (letter == 'A') {
            oracle_expect(oracle, field, GitChangeKind::Added, false);
        } else if (letter == 'M' || letter == 'T') {
            bool is_same = !is_assumed_unchanged && kind == ModelKind::File &&
                           model_kind_is_base_kind(kind, base_file->mode) && model_file_holds_pair(fixture, field) &&
                           model_file_has_base_content(fixture, oracle, field, kind, object_id_size);
            if (!is_same) oracle_expect(oracle, field, GitChangeKind::Modified, false);
        } else if (letter == 'D') {
            if (kind == ModelKind::None || oracle_is_below_submodule(oracle, field)) {
                oracle_expect(oracle, field, GitChangeKind::Removed, false);
            } else if (entry != nullptr || !model_kind_is_base_kind(kind, base_file->mode) ||
                       !model_file_has_base_content(fixture, oracle, field, kind, object_id_size)) {
                oracle_expect(oracle, field, GitChangeKind::Modified, false);
            }
        } else {
            CHECK(letter == 'U');
        }
    }

    // Rule 7: a submodule is compared through the index, which git diff does not do.
    for (uint32_t entry_index = 0; entry_index < oracle->index_entry_count; entry_index += 1) {
        const OracleIndexEntry *entry = &oracle->index_entries[entry_index];
        if ((entry->mode & GIT_MODE_KIND_MASK) != GIT_MODE_SUBMODULE || entry->stage != 0) continue;
        const OracleBaseFile *base_file = oracle_find_base_file(oracle, entry->path);
        bool has_base_content = base_file != nullptr && (base_file->mode & GIT_MODE_KIND_MASK) == GIT_MODE_SUBMODULE &&
                                git_object_id_equals(base_file->id, entry->id);
        ModelKind kind = model_disk_kind(fixture, entry->path);
        if (oracle_tag_is_unexamined(entry->tag)) {
            if (!has_base_content)
                oracle_expect(oracle, entry->path, base_file == nullptr ? GitChangeKind::Added : GitChangeKind::Modified,
                              false);
        } else if (kind == ModelKind::None) {
            if (base_file != nullptr) oracle_expect(oracle, entry->path, GitChangeKind::Removed, false);
        } else if (base_file == nullptr) {
            oracle_expect(oracle, entry->path, GitChangeKind::Added, false);
        } else if (kind != ModelKind::Directory || !has_base_content) {
            oracle_expect(oracle, entry->path, GitChangeKind::Modified, false);
        }
    }
    for (uint32_t file_index = 0; file_index < oracle->base_file_count; file_index += 1) {
        const OracleBaseFile *base_file = &oracle->base_files[file_index];
        if ((base_file->mode & GIT_MODE_KIND_MASK) != GIT_MODE_SUBMODULE) continue;
        const OracleIndexEntry *entry = oracle_find_index_entry(oracle, base_file->path);
        if (entry != nullptr && (entry->mode & GIT_MODE_KIND_MASK) == GIT_MODE_SUBMODULE) continue;
        if (entry != nullptr && entry->stage != 0) continue;
        bool is_assumed_unchanged = entry != nullptr && oracle_tag_is_unexamined(entry->tag);
        bool is_removed = !is_assumed_unchanged && model_disk_kind(fixture, base_file->path) == ModelKind::None;
        oracle_expect(oracle, base_file->path, is_removed ? GitChangeKind::Removed : GitChangeKind::Modified, false);
    }

    // Rule 8: an untracked directory is one item once it holds too many files.
    uint32_t untracked_count = oracle_count_fields(sections[4]);
    String *untracked_paths = arena_allocate_array<String>(arena, untracked_count + 1);
    String *untracked_tops = arena_allocate_array<String>(arena, untracked_count + 1);
    ASSERT(untracked_paths != nullptr && untracked_tops != nullptr);
    untracked_count = 0;
    for (uint64_t offset = 0; oracle_next_field(sections[4], &offset, &field);) {
        if (oracle_find_base_file(oracle, field) != nullptr) continue;
        String top = {};
        for (uint64_t slash_offset = string_find_byte(field, '/', 0);
             slash_offset != INVALID_OFFSET && slash_offset + 1 < field.size;
             slash_offset = string_find_byte(field, '/', slash_offset + 1)) {
            String prefix = string_slice(field, 0, slash_offset + 1);
            if (oracle_tracks_below(oracle, prefix)) continue;
            top = prefix;
            break;
        }
        untracked_paths[untracked_count] = field;
        untracked_tops[untracked_count] = top;
        untracked_count += 1;
    }
    for (uint32_t path_index = 0; path_index < untracked_count; path_index += 1) {
        String path = untracked_paths[path_index];
        String top = untracked_tops[path_index];
        uint32_t file_count = 0;
        bool is_first = true;
        for (uint32_t other_index = 0; top.size > 0 && other_index < untracked_count; other_index += 1) {
            if (!string_equals(untracked_tops[other_index], top)) continue;
            if (file_count == 0) is_first = other_index == path_index;
            file_count += 1;
        }
        if (file_count > GIT_UNTRACKED_DIRECTORY_FILE_LIMIT) {
            if (is_first) oracle_expect(oracle, top, GitChangeKind::Untracked, true);
        } else {
            oracle_expect(oracle, path, GitChangeKind::Untracked, path.data[path.size - 1] == '/');
        }
    }

    String *paths = arena_allocate_array<String>(arena, oracle->item_count + 1);
    uint32_t *indices = arena_allocate_array<uint32_t>(arena, oracle->item_count + 1);
    ExpectedItem *sorted_items = arena_allocate_array<ExpectedItem>(arena, oracle->item_count + 1);
    ASSERT(paths != nullptr && indices != nullptr && sorted_items != nullptr);
    for (uint32_t item_index = 0; item_index < oracle->item_count; item_index += 1) {
        paths[item_index] = oracle->items[item_index].path;
        indices[item_index] = item_index;
    }
    sort_strings(paths, indices, oracle->item_count);
    for (uint32_t item_index = 0; item_index < oracle->item_count; item_index += 1) {
        sorted_items[item_index] = oracle->items[indices[item_index]];
    }
    oracle->items = sorted_items;
}

// Lists the changed files against `revision` and compares them with what git says. Returns whether
// they agree; `label` and the two numbers name the state in a failure report.
static bool check_against_git(Fixture *fixture, const char *revision, GitChangedFiles *changed_files, const char *label,
                              uint64_t seed, uint32_t round) {
    arena_rewind(&fixture->scratch, 0);
    Run run = {};
    run_open(fixture, revision, &run);
    run_list(&run, changed_files);
    Oracle oracle = {};
    oracle_build(fixture, revision, run.repository.object_id_size, &oracle);
    bool is_equal = run.result == GitResult::Ok && changed_files->count == oracle.item_count && !changed_files->is_truncated;
    for (uint32_t item_index = 0; is_equal && item_index < oracle.item_count; item_index += 1) {
        const GitChangedFile *item = &changed_files->items[item_index];
        const ExpectedItem *expected = &oracle.items[item_index];
        is_equal = string_equals(item->path, expected->path) && item->kind == expected->kind &&
                   item->is_directory == expected->is_directory && !item->is_unverified;
    }
    CHECK(is_equal);
    if (!is_equal) {
        fprintf(stderr, "  %s: seed 0x%llx round %u base %s: result %d, expected:\n", label, (unsigned long long)seed, round,
                revision != nullptr ? revision : "(none)", (int)run.result);
        for (uint32_t item_index = 0; item_index < oracle.item_count && item_index < 200; item_index += 1) {
            fprintf(stderr, "    %-10s %.*s%s\n", change_kind_name(oracle.items[item_index].kind),
                    (int)oracle.items[item_index].path.size, (const char *)oracle.items[item_index].path.data,
                    oracle.items[item_index].is_directory ? " (directory)" : "");
        }
        fprintf(stderr, "  actual:\n");
        changed_files_print(changed_files);
    }
    if (run.result == GitResult::Ok) changed_files_check_invariants(changed_files, &run);
    run_close(&run);
    return is_equal;
}

static void test_tracked_files() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "unchanged.txt", "one\n");
    work_write(&fixture, "modified.txt", "two\n");
    work_write(&fixture, "removed.txt", "three\n");
    work_write(&fixture, "directory/inner.txt", "four\n");
    work_write(&fixture, "directory/removed.txt", "five\n");
    work_write(&fixture, "directory/deep/unchanged.txt", "six\n");
    work_write(&fixture, "gone/a.txt", "seven\n");
    work_write(&fixture, "gone/b/c.txt", "eight\n");
    git(&fixture, "add . && git commit -q -m first");
    work_write(&fixture, "modified.txt", "two changed\n");
    work_write(&fixture, "directory/inner.txt", "four changed\n");
    work_write(&fixture, "added.txt", "new\n");
    work_write(&fixture, "directory/added.txt", "new\n");
    git(&fixture, "add added.txt directory/added.txt");
    work_remove(&fixture, "removed.txt");
    work_remove(&fixture, "directory/removed.txt");
    git(&fixture, "rm -q -r --cached gone/b && rm -r gone");

    GitChangedFiles changed_files = {};
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    run_list(&run, &changed_files);
    CHECK_LIST(
        &changed_files, &run,
        "A added.txt\nA directory/added.txt\nM directory/inner.txt\nR directory/removed.txt\nR gone/a.txt\nR gone/b/c.txt\n"
        "M modified.txt\nR removed.txt\n");
    CHECK(changed_files.index_fingerprint != 0 && changed_files.index_fingerprint == git_index_fingerprint(&run.repository));
    CHECK(!changed_files.has_seen_index_lock && !changed_files.is_truncated);
    run_close(&run);
    check_against_git(&fixture, "HEAD", &changed_files, "tracked files", 0, 0);
    git_changed_files_destroy(&changed_files);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

static void expect_list(Fixture *fixture, const char *revision, GitChangedFiles *changed_files, const char *expected_lines,
                        int32_t line) {
    arena_rewind(&fixture->scratch, 0);
    Run run = {};
    run_open(fixture, revision, &run);
    run_list(&run, changed_files);
    changed_files_check(changed_files, &run, expected_lines, line);
    run_close(&run);
}

#define EXPECT_LIST(fixture, revision, changed_files, expected_lines)                                                       \
    expect_list(fixture, revision, changed_files, expected_lines, __LINE__)

// Writes `count` files "<stem><number><suffix>" with distinct content.
static void work_write_numbered(Fixture *fixture, const char *stem, const char *suffix, uint32_t count) {
    uint64_t scratch_mark = fixture->scratch.used_size;
    for (uint32_t file_index = 0; file_index < count; file_index += 1) {
        arena_rewind(&fixture->scratch, scratch_mark);
        char path[512];
        char content[64];
        snprintf(path, sizeof(path), "%s%u%s", stem, file_index, suffix);
        snprintf(content, sizeof(content), "content %u\n", file_index);
        work_write(fixture, path, content);
    }
}

static void test_untracked_files() {
    Fixture fixture = fixture_create();
    work_write(&fixture, ".gitignore", "*.log\n/build/\n!keep.log\nignored-directory/\n");
    work_write(&fixture, "tracked.txt", "one\n");
    work_write(&fixture, "source/main.c", "int main;\n");
    work_write(&fixture, "source/.gitignore", "*.o\n/generated/\n");
    work_write(&fixture, "ignored-directory/tracked.txt", "tracked although ignored\n");
    work_write(&fixture, "tracked.log", "tracked although ignored\n");
    git(&fixture, "add -f . && git commit -q -m first");

    work_write(&fixture, "new.txt", "new\n");
    work_write(&fixture, "debug.log", "ignored\n");
    work_write(&fixture, "keep.log", "included again\n");
    work_write(&fixture, "build/output.txt", "ignored directory\n");
    work_write(&fixture, "source/new.c", "new\n");
    work_write(&fixture, "source/main.o", "ignored\n");
    work_write(&fixture, "source/generated/table.c", "ignored\n");
    work_write(&fixture, "source/build/kept.c", "the pattern is anchored to the top\n");
    work_write(&fixture, "ignored-directory/new.txt", "below an ignored directory with a tracked file\n");
    work_write(&fixture, "ignored-directory/tracked.txt", "changed\n");
    work_write(&fixture, "tracked.log", "changed\n");
    work_write(&fixture, "fresh/a.txt", "a\n");
    work_write(&fixture, "fresh/deep/b.txt", "b\n");
    work_write(&fixture, "fresh/deep/c.log", "ignored\n");
    work_write(&fixture, "only-ignored/a.log", "ignored\n");
    work_write(&fixture, "only-ignored/deep/b.log", "ignored\n");
    mkdir(work_path(&fixture, "empty-directory"), 0755);
    work_write(&fixture, ".git/info/exclude", "*.excluded\n");
    work_write(&fixture, "local.excluded", "ignored\n");
    CHECK(symlink("tracked.txt", work_path(&fixture, "link-to-file")) == 0);
    CHECK(symlink("source", work_path(&fixture, "link-to-directory")) == 0);
    CHECK(mkfifo(work_path(&fixture, "pipe"), 0644) == 0);

    GitChangedFiles changed_files = {};
    EXPECT_LIST(&fixture, "HEAD", &changed_files,
                "U fresh/a.txt\nU fresh/deep/b.txt\nM ignored-directory/tracked.txt\nU keep.log\nU link-to-directory\nU "
                "link-to-file\n"
                "U new.txt\nU source/build/kept.c\nU source/new.c\nM tracked.log\n");
    check_against_git(&fixture, "HEAD", &changed_files, "untracked files", 0, 0);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

static void test_untracked_directories() {
    Fixture fixture = fixture_create();
    work_write(&fixture, ".gitignore", "*.log\n");
    work_write(&fixture, "source/main.c", "int main;\n");
    git(&fixture, "add . && git commit -q -m first");
    // At the limit a directory is listed file by file; one file more makes it one item. Ignored
    // files do not count, files of nested directories do.
    work_write_numbered(&fixture, "at-limit/file", ".txt", GIT_UNTRACKED_DIRECTORY_FILE_LIMIT - 6);
    work_write_numbered(&fixture, "at-limit/deep/deeper/file", ".txt", 6);
    work_write_numbered(&fixture, "at-limit/ignored", ".log", 40);
    work_write_numbered(&fixture, "over-limit/file", ".txt", GIT_UNTRACKED_DIRECTORY_FILE_LIMIT - 6);
    work_write_numbered(&fixture, "over-limit/deep/deeper/file", ".txt", 7);
    work_write_numbered(&fixture, "source/new/file", ".txt", GIT_UNTRACKED_DIRECTORY_FILE_LIMIT + 1);
    work_write_numbered(&fixture, "source/few/file", ".txt", 3);
    // Names that sort between "over-limit" and what lies below it.
    work_write(&fixture, "over-limit-sibling.txt", "x\n");
    work_write(&fixture, "over-limit.txt", "x\n");
    work_write(&fixture, "over-limit!/a.txt", "x\n");
    work_write(&fixture, "over-limit0", "x\n");

    GitChangedFiles changed_files = {};
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    run_list(&run, &changed_files);
    CHECK(run.result == GitResult::Ok && changed_files.count == GIT_UNTRACKED_DIRECTORY_FILE_LIMIT + 3 + 6);
    uint32_t directory_count = 0;
    for (uint32_t item_index = 0; item_index < changed_files.count; item_index += 1) {
        const GitChangedFile *item = &changed_files.items[item_index];
        CHECK(item->kind == GitChangeKind::Untracked);
        if (!item->is_directory) continue;
        directory_count += 1;
        CHECK(string_equals(item->path, string_literal("over-limit/")) ||
              string_equals(item->path, string_literal("source/new/")));
    }
    CHECK(directory_count == 2);
    run_close(&run);
    check_against_git(&fixture, "HEAD", &changed_files, "untracked directories", 0, 0);

    // The directories git lists as a whole are the ones that are counted.
    String directories = git(&fixture, "ls-files --others --exclude-standard --directory --no-empty-directory");
    CHECK(string_equals(directories,
                        string_literal("at-limit/\nover-limit!/\nover-limit-sibling.txt\nover-limit.txt\nover-limit/\n"
                                       "over-limit0\nsource/few/\nsource/new/")));
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// The bytes one listing read from files.
static uint64_t list_hashed_size(Fixture *fixture, const char *revision, GitChangedFiles *changed_files,
                                 const char *expected_lines, int32_t line) {
    expect_list(fixture, revision, changed_files, expected_lines, line);
    return changed_files->hashed_size;
}

#define LIST_HASHED_SIZE(fixture, revision, changed_files, expected_lines)                                                  \
    list_hashed_size(fixture, revision, changed_files, expected_lines, __LINE__)

static void test_hashing_and_racy_margin() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "old.txt", "0123456789\n");
    work_write(&fixture, "recent.txt", "0123456789\n");
    work_write(&fixture, "changed.txt", "0123456789\n");
    work_write(&fixture, "untouched.txt", "0123456789\n");
    CHECK(symlink("old.txt", work_path(&fixture, "link")) == 0);
    git(&fixture, "add . && git commit -q -m first");
    GitChangedFiles changed_files = {};
    // Nothing was touched since git wrote the index: nothing is read.
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 0);
    CHECK(changed_files.hashed_files.count == 0);

    // Written again with the same content: read, found equal. The file modified long ago is
    // remembered; the one modified just now is read again by the next run.
    work_write(&fixture, "old.txt", "0123456789\n");
    uint64_t write_time = time_now_nanoseconds();
    work_write(&fixture, "recent.txt", "0123456789\n");
    work_write(&fixture, "changed.txt", "0123456780\n");
    work_set_times(&fixture, "old.txt", 60);
    work_set_times(&fixture, "changed.txt", 60);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\n") == 33);
    uint64_t first_run_count = changed_files.hashed_files.count;
    uint64_t second_run_hashed_size = LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\n");
    // Only a machine that took most of the margin for these two runs may have remembered the file.
    if (time_now_nanoseconds() - write_time < GIT_HASH_RACY_MARGIN_NANOSECONDS * 3 / 4) {
        CHECK(first_run_count == 2 && second_run_hashed_size == 11 && changed_files.hashed_files.count == 2);
    } else {
        printf("  (two runs took too long for the test of a file modified just now)\n");
    }
    // Once its modification lies before the margin it is remembered as well.
    work_set_times(&fixture, "recent.txt", (int64_t)(GIT_HASH_RACY_MARGIN_NANOSECONDS / 1000000000) + 1);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\n") == 11);
    CHECK(changed_files.hashed_files.count == 3);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\n") == 0);
    // A modification in the future is never before the margin.
    work_set_times(&fixture, "recent.txt", -3600);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\n") == 11);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\n") == 11);
    work_set_times(&fixture, "recent.txt", 60);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\n") == 11);

    // A remembered file is read again when it changes, and its entry is replaced.
    work_write(&fixture, "changed.txt", "0123456789\n");
    work_set_times(&fixture, "changed.txt", 50);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 11);
    CHECK(changed_files.hashed_files.count == 3);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 0);

    // A symbolic link is hashed as the path it holds.
    work_remove(&fixture, "link");
    CHECK(symlink("old.txt", work_path(&fixture, "link")) == 0);
    work_set_times(&fixture, "link", 60);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 7);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 0);
    work_remove(&fixture, "link");
    CHECK(symlink("new.txt", work_path(&fixture, "link")) == 0);
    work_set_times(&fixture, "link", 60);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M link\n") == 7);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M link\n") == 0);
    check_against_git(&fixture, "HEAD", &changed_files, "hashing", 0, 0);

    // The list is the same without the remembered files.
    GitChangedFiles fresh_changed_files = {};
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &fresh_changed_files, "M link\n") == 40);
    git_changed_files_destroy(&fresh_changed_files);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// A file that changed in the instant in which git wrote the index has the stat() values of its
// index entry and other content (rule 2).
static void test_index_racy_entries() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "a.txt", "0123456789\n");
    work_write(&fixture, "b.txt", "0123456789\n");
    work_set_times(&fixture, "a.txt", 100);
    work_set_times(&fixture, "b.txt", 100);
    git(&fixture, "add . && git commit -q -m first");
    GitChangedFiles changed_files = {};
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 0);
    // An index that is not younger than the files proves nothing about them.
    struct stat status_a;
    struct stat status_b;
    CHECK(lstat(work_path(&fixture, "a.txt"), &status_a) == 0 && lstat(work_path(&fixture, "b.txt"), &status_b) == 0);
    time_t oldest_seconds = minimum(status_a.st_mtimespec.tv_sec, status_b.st_mtimespec.tv_sec);
    time_t youngest_seconds = maximum(status_a.st_mtimespec.tv_sec, status_b.st_mtimespec.tv_sec);
    struct timeval times[2] = {{oldest_seconds, 0}, {oldest_seconds, 0}};
    CHECK(utimes(work_path(&fixture, ".git/index"), times) == 0);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 22);
    CHECK(changed_files.hashed_files.count == 2);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 0);
    times[0].tv_sec = youngest_seconds + 1;
    times[1].tv_sec = youngest_seconds + 1;
    CHECK(utimes(work_path(&fixture, ".git/index"), times) == 0);
    GitChangedFiles fresh_changed_files = {};
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &fresh_changed_files, "") == 0);
    git_changed_files_destroy(&fresh_changed_files);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

static void bytes_write_uint32(uint8_t *bytes, uint64_t value) {
    for (uint32_t byte_index = 0; byte_index < 4; byte_index += 1)
        bytes[byte_index] = (uint8_t)(value >> (24 - 8 * byte_index));
}

// Gives the first entry of the index the times of the file `relative_path` as they are now and the
// size `size`, and writes the index without its checksum, as git does with index.skipHash.
static void index_set_first_entry_status(Fixture *fixture, const char *relative_path, uint32_t size) {
    constexpr uint64_t ENTRY_OFFSET = 12;
    constexpr uint64_t CHECKSUM_SIZE = 20;
    struct stat status;
    CHECK(lstat(work_path(fixture, relative_path), &status) == 0);
    String content = {};
    test_file_read(string_from_c_string(work_path(fixture, ".git/index")), &fixture->scratch, &content);
    CHECK(content.size > ENTRY_OFFSET + 62 + CHECKSUM_SIZE);
    if (content.size <= ENTRY_OFFSET + 62 + CHECKSUM_SIZE) return;
    uint8_t *bytes = arena_allocate(&fixture->scratch, content.size, 1);
    memcpy(bytes, content.data, content.size);
    bytes_write_uint32(bytes + ENTRY_OFFSET + 0, (uint64_t)status.st_ctimespec.tv_sec);
    bytes_write_uint32(bytes + ENTRY_OFFSET + 4, (uint64_t)status.st_ctimespec.tv_nsec);
    bytes_write_uint32(bytes + ENTRY_OFFSET + 8, (uint64_t)status.st_mtimespec.tv_sec);
    bytes_write_uint32(bytes + ENTRY_OFFSET + 12, (uint64_t)status.st_mtimespec.tv_nsec);
    bytes_write_uint32(bytes + ENTRY_OFFSET + 36, size);
    memset(bytes + content.size - CHECKSUM_SIZE, 0, CHECKSUM_SIZE);
    work_write(fixture, string_literal(".git/index"), String{bytes, content.size});
}

// Rule 2 where the content of a file is not that of its index entry: with the stat() values of the
// entry the file is not read, unless the entry has the size 0 git gives an entry it could not trust.
static void test_index_entry_of_size_zero() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "a.txt", "0123456789\n");
    work_write(&fixture, "empty.txt", "");
    git(&fixture, "add . && git commit -q -m first");
    GitChangedFiles changed_files = {};

    work_write(&fixture, "a.txt", "0123456780\n");
    work_set_times(&fixture, "a.txt", 100);
    index_set_first_entry_status(&fixture, "a.txt", 11);
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    GitIndex index = {};
    String index_path = path_join(fixture.work_tree_path, string_literal(".git/index"), &fixture.scratch);
    CHECK(git_index_read(&index, index_path, run.repository.object_id_size) == GitResult::Ok);
    struct stat status;
    CHECK(lstat(work_path(&fixture, "a.txt"), &status) == 0);
    CHECK(index.entry_count == 2 && string_equals(index.entries[0].path, string_literal("a.txt")) &&
          index.entries[0].size == 11 && index.entries[0].modified_seconds == (uint32_t)status.st_mtimespec.tv_sec &&
          index.entries[0].changed_seconds == (uint32_t)status.st_ctimespec.tv_sec &&
          index.entries[0].changed_nanoseconds == (uint32_t)status.st_ctimespec.tv_nsec);
    git_index_destroy(&index);
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "");
    CHECK(changed_files.hashed_size == 0 && changed_files.hashed_files.count == 0);
    run_close(&run);
    check_against_git(&fixture, "HEAD", &changed_files, "stat() values of the index entry, other content", 0, 0);

    // The same with an empty file and size 0 in the entry: read, while the file that is empty in
    // the index as well is not.
    work_write(&fixture, "a.txt", "");
    work_set_times(&fixture, "a.txt", 100);
    index_set_first_entry_status(&fixture, "a.txt", 0);
    EXPECT_LIST(&fixture, "HEAD", &changed_files, "M a.txt\n");
    CHECK(changed_files.hashed_size == 0 && changed_files.hashed_files.count == 1);
    check_against_git(&fixture, "HEAD", &changed_files, "index entry of size 0", 0, 0);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

static void work_write_bytes(Fixture *fixture, const char *relative_path, const uint8_t *data, uint64_t size) {
    work_write(fixture, string_from_c_string(relative_path), String{data, size});
}

// Rule 4.
static void test_line_terminators() {
    Fixture fixture = fixture_create();
    constexpr uint64_t PIECE_SIZE = 1 << 18;
    uint8_t *long_content = arena_allocate(&fixture.arena, 2 * PIECE_SIZE + 64, 1);
    memset(long_content, 'x', PIECE_SIZE - 1);
    memcpy(long_content + PIECE_SIZE - 1, "\ntail\n", 6);
    work_write(&fixture, "converted.txt", "a\nb\nc\n");
    work_write(&fixture, "changed.txt", "a\nb\n");
    work_write(&fixture, "pairs-in-base.txt", "x\r\ny\n");
    work_write(&fixture, "ends-in-carriage-return.txt", "a\n\r");
    work_write(&fixture, "lone-carriage-returns.txt", "a\rb\rc\n");
    work_write(&fixture, "staged-pairs.txt", "a\nb\n");
    work_write_bytes(&fixture, "pair-across-pieces.txt", long_content, PIECE_SIZE + 5);
    git(&fixture, "add . && git commit -q -m first");

    work_write(&fixture, "converted.txt", "a\r\nb\r\nc\r\n");
    work_write(&fixture, "changed.txt", "a\r\nB\r\n");
    work_write(&fixture, "pairs-in-base.txt", "x\r\r\ny\r\n");
    work_write(&fixture, "ends-in-carriage-return.txt", "a\r\n\r");
    work_write(&fixture, "lone-carriage-returns.txt", "a\rb\rc\r\n");
    memcpy(long_content + PIECE_SIZE - 1, "\r\ntail\r\n", 8);
    work_write_bytes(&fixture, "pair-across-pieces.txt", long_content, PIECE_SIZE + 7);
    // Content that is what the index holds is compared through the index, read or not.
    work_write(&fixture, "staged-pairs.txt", "a\r\nb\r\n");
    git(&fixture, "add staged-pairs.txt");
    const char *names[] = {"converted.txt",
                           "changed.txt",
                           "pairs-in-base.txt",
                           "ends-in-carriage-return.txt",
                           "lone-carriage-returns.txt",
                           "pair-across-pieces.txt"};
    for (const char *name : names) work_set_times(&fixture, name, 60);

    GitChangedFiles changed_files = {};
    uint64_t converted_size = 9 + 6 + 7 + 4 + 7 + PIECE_SIZE + 7;
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\nM staged-pairs.txt\n") == 2 * converted_size);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\nM staged-pairs.txt\n") == 0);
    work_write(&fixture, "staged-pairs.txt", "a\r\nb\r\n");
    work_set_times(&fixture, "staged-pairs.txt", 60);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\nM staged-pairs.txt\n") == 12);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M changed.txt\nM staged-pairs.txt\n") == 0);
    check_against_git(&fixture, "HEAD", &changed_files, "line terminators", 0, 0);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// A file of several megabytes is hashed in pieces; git says whether the hash is right.
static void test_large_file() {
    Fixture fixture = fixture_create();
    uint64_t size = (memory_is_guarded() ? 1ull << 20 : 5ull << 20) + 3;
    uint8_t *content = arena_allocate(&fixture.arena, size, 1);
    uint64_t random_state = 0xC0FFEE0001ull;
    for (uint64_t offset = 0; offset < size; offset += 1) content[offset] = (uint8_t)(random_next(&random_state) >> 32);
    work_write_bytes(&fixture, "large.bin", content, size);
    work_write_bytes(&fixture, "large-changed.bin", content, size);
    work_write(&fixture, "empty.txt", "");
    git(&fixture, "add . && git commit -q -m first");
    work_write_bytes(&fixture, "large.bin", content, size);
    content[size - 1] ^= 1;
    work_write_bytes(&fixture, "large-changed.bin", content, size);
    work_write(&fixture, "empty.txt", "");
    work_set_times(&fixture, "large.bin", 60);
    work_set_times(&fixture, "large-changed.bin", 60);
    GitChangedFiles changed_files = {};
    uint64_t pair_count = 0;
    for (uint64_t offset = 0; offset + 1 < size; offset += 1)
        pair_count += content[offset] == '\r' && content[offset + 1] == '\n' ? 1 : 0;
    CHECK(pair_count > 0);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M large-changed.bin\n") == 4 * size);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "M large-changed.bin\n") == 0);
    check_against_git(&fixture, "HEAD", &changed_files, "large file", 0, 0);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// hashed_file_size_limit and hashed_size_limit: what may not be read is Modified and unverified.
static void test_hash_limits() {
    Fixture fixture = fixture_create();
    const char *names[] = {"a.txt", "b.txt", "c.txt", "d.txt"};
    for (const char *name : names) work_write(&fixture, name, "0123456789\n");
    work_write(&fixture, "big.txt", "0123456789 0123456789 0123456789\n");
    CHECK(symlink("0123456789", work_path(&fixture, "link")) == 0);
    git(&fixture, "add . && git commit -q -m first");
    for (const char *name : names) {
        work_write(&fixture, name, "0123456789\n");
        work_set_times(&fixture, name, 60);
    }
    work_write(&fixture, "c.txt", "012345678\r\n");
    work_set_times(&fixture, "c.txt", 60);
    work_write(&fixture, "big.txt", "0123456789 0123456789 0123456789\n");
    work_set_times(&fixture, "big.txt", 60);
    work_remove(&fixture, "link");
    CHECK(symlink("0123456789", work_path(&fixture, "link")) == 0);
    work_set_times(&fixture, "link", 60);

    GitChangedFiles changed_files = {};
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    run.request.hashed_file_size_limit = 32;
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "V big.txt\nM c.txt\n");
    CHECK(changed_files.hashed_size == 11 * 3 + 11 * 2 + 10 && changed_files.hashed_files.count == 5);
    run.request.hashed_file_size_limit = 33;
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "M c.txt\n");
    CHECK(changed_files.hashed_size == 33 && changed_files.hashed_files.count == 6);
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "M c.txt\n");
    CHECK(changed_files.hashed_size == 0);

    // The files are read in the order of their paths until the next one does not fit; the second
    // pass over a file with "\r\n" counts as well.
    struct Case {
        uint64_t limit;
        const char *expected_lines;
        uint64_t hashed_size;
    };
    const Case cases[] = {
        {0, "V a.txt\nV b.txt\nV big.txt\nV c.txt\nV d.txt\nV link\n", 0},
        {10, "V a.txt\nV b.txt\nV big.txt\nV c.txt\nV d.txt\n", 10},
        {11, "V b.txt\nV big.txt\nV c.txt\nV d.txt\nV link\n", 11},
        {32, "V big.txt\nV c.txt\nV d.txt\n", 32},
        {67, "V c.txt\nV d.txt\nV link\n", 66},
        {79, "M c.txt\nV d.txt\nV link\n", 77},
        {89, "M c.txt\nV link\n", 88},
        {98, "M c.txt\n", 98},
    };
    for (const Case &test_case : cases) {
        GitChangedFiles limited_changed_files = {};
        run.request.hashed_size_limit = test_case.limit;
        run_list(&run, &limited_changed_files);
        CHECK_LIST(&limited_changed_files, &run, test_case.expected_lines);
        CHECK(limited_changed_files.hashed_size == test_case.hashed_size);
        git_changed_files_destroy(&limited_changed_files);
    }
    // What earlier runs remembered is not read and takes nothing from the limit.
    run.request.hashed_size_limit = 0;
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "M c.txt\n");
    run_close(&run);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// The remembered files survive runs up to GIT_HASHED_FILE_LIMIT; a run that finds them full starts empty.
static void test_hashed_file_limit() {
    Fixture fixture = fixture_create();
    const char *names[] = {"a.txt", "b.txt", "c.txt"};
    for (const char *name : names) work_write(&fixture, name, "0123456789\n");
    git(&fixture, "add . && git commit -q -m first");
    for (const char *name : names) {
        work_write(&fixture, name, "0123456789\n");
        work_set_times(&fixture, name, 60);
    }
    GitChangedFiles changed_files = {};
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 33);
    CHECK(changed_files.hashed_files.count == 3 && changed_files.hashed_files.capacity == GIT_HASHED_FILE_LIMIT);
    CHECK(changed_files.hashed_file_index.entry_count == 3);

    // Entries of other files up to one below the limit: the next run can keep one more.
    array_clear(&changed_files.hashed_files);
    hash_index_clear(&changed_files.hashed_file_index);
    for (uint32_t file_index = 0; file_index + 1 < GIT_HASHED_FILE_LIMIT; file_index += 1) {
        GitHashedFile *hashed = array_append(&changed_files.hashed_files);
        hashed->path_hash = hash_uint64(file_index);
        hashed->size = 11;
        CHECK(hash_index_insert(&changed_files.hashed_file_index, hashed->path_hash, file_index));
    }
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 33);
    CHECK(changed_files.hashed_files.count == GIT_HASHED_FILE_LIMIT);
    CHECK(changed_files.hashed_file_index.entry_count == GIT_HASHED_FILE_LIMIT);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 33);
    CHECK(changed_files.hashed_files.count == 3 && changed_files.hashed_file_index.entry_count == 3);
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files, "") == 0);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Rule 5: what the flags of an index entry say.
static void test_index_flags() {
    Fixture fixture = fixture_create();
    const char *names[] = {"assumed-changed.txt", "assumed-removed.txt", "assumed-staged.txt",
                           "skipped-changed.txt", "skipped-removed.txt", "plain.txt"};
    for (const char *name : names) work_write(&fixture, name, "one\n");
    git(&fixture, "add . && git commit -q -m first");
    work_write(&fixture, "assumed-staged.txt", "staged\n");
    work_write(&fixture, "assumed-added.txt", "added\n");
    work_write(&fixture, "skipped-added.txt", "added\n");
    git(&fixture, "add assumed-staged.txt assumed-added.txt skipped-added.txt");
    git(&fixture,
        "update-index --assume-unchanged assumed-changed.txt assumed-removed.txt assumed-staged.txt assumed-added.txt");
    git(&fixture, "update-index --skip-worktree skipped-changed.txt skipped-removed.txt skipped-added.txt");
    work_write(&fixture, "assumed-changed.txt", "changed\n");
    work_write(&fixture, "skipped-changed.txt", "changed\n");
    work_write(&fixture, "assumed-staged.txt", "changed after staging\n");
    work_remove(&fixture, "assumed-removed.txt");
    work_remove(&fixture, "assumed-added.txt");
    work_remove(&fixture, "skipped-removed.txt");
    work_write(&fixture, "intended.txt", "not staged yet\n");
    work_write(&fixture, "intended-removed.txt", "not staged yet\n");
    git(&fixture, "add -N intended.txt intended-removed.txt");
    work_remove(&fixture, "intended-removed.txt");

    GitChangedFiles changed_files = {};
    uint64_t system_call_count_before = git_system_call_count.load();
    CHECK(LIST_HASHED_SIZE(&fixture, "HEAD", &changed_files,
                           "A assumed-added.txt\nM assumed-staged.txt\nA intended.txt\nA skipped-added.txt\n") == 0);
    check_against_git(&fixture, "HEAD", &changed_files, "index flags", 0, 0);
    CHECK(git_system_call_count.load() > system_call_count_before);
    // Without a base everything the index holds is Added, also what is assumed unchanged or skipped and absent.
    EXPECT_LIST(&fixture, nullptr, &changed_files,
                "A assumed-added.txt\nA assumed-changed.txt\nA assumed-removed.txt\nA assumed-staged.txt\nA intended.txt\nA "
                "plain.txt\nA skipped-added.txt\nA skipped-changed.txt\nA skipped-removed.txt\n");
    check_against_git(&fixture, nullptr, &changed_files, "index flags without base", 0, 0);

    // A file that was only meant to be added is compared by content when the base holds its path.
    git(&fixture, "commit -q -m second && git rm -q --cached plain.txt && git add -N plain.txt");
    EXPECT_LIST(&fixture, "HEAD", &changed_files, "A intended.txt\n");
    work_write(&fixture, "plain.txt", "two\n");
    EXPECT_LIST(&fixture, "HEAD", &changed_files, "A intended.txt\nM plain.txt\n");
    check_against_git(&fixture, "HEAD", &changed_files, "intent to add over a base file", 0, 0);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Rule 5: a sparse checkout, with an index that holds whole directories as one entry.
static void test_sparse_index() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "top.txt", "one\n");
    work_write(&fixture, "kept/a.txt", "one\n");
    work_write(&fixture, "kept/deep/b.txt", "one\n");
    work_write(&fixture, "sparse/a.txt", "one\n");
    work_write(&fixture, "sparse/deep/b.txt", "one\n");
    work_write(&fixture, "other/c.txt", "one\n");
    git(&fixture, "add . && git commit -q -m first && git branch old");
    work_write(&fixture, "sparse/a.txt", "two\n");
    work_write(&fixture, "kept/a.txt", "two\n");
    git(&fixture, "commit -q -a -m second");
    git(&fixture, "sparse-checkout init --cone --sparse-index && git sparse-checkout set kept");
    struct stat status;
    CHECK(lstat(work_path(&fixture, "sparse"), &status) != 0);

    GitChangedFiles changed_files = {};
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    GitIndex index = {};
    String index_path = path_join(fixture.work_tree_path, string_literal(".git/index"), &fixture.scratch);
    CHECK(git_index_read(&index, index_path, run.repository.object_id_size) == GitResult::Ok);
    uint32_t sparse_directory_count = 0;
    for (uint32_t entry_index = 0; entry_index < index.entry_count; entry_index += 1) {
        sparse_directory_count += index.entries[entry_index].mode == GIT_MODE_DIRECTORY ? 1 : 0;
    }
    CHECK(sparse_directory_count == 2);
    git_index_destroy(&index);
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "");
    run_close(&run);

    // Against the older base only what is checked out is compared; a file that exists below a
    // sparse directory is not untracked.
    work_write(&fixture, "kept/deep/b.txt", "changed\n");
    work_write(&fixture, "kept/new.txt", "new\n");
    work_write(&fixture, "sparse/a.txt", "present although skipped\n");
    EXPECT_LIST(&fixture, "old", &changed_files, "M kept/a.txt\nM kept/deep/b.txt\nU kept/new.txt\n");
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Rule 6 and the kinds: the base and the index hold different paths.
static void test_base_and_index_differ() {
    Fixture fixture = fixture_create();
    work_write(&fixture, ".gitignore", "*.ignored\n");
    const char *names[] = {"same.txt",        "changed.txt",        "removed.txt",           "kept.ignored",
                           "changed.ignored", "directory/same.txt", "directory/changed.txt", "left/alone.txt"};
    for (const char *name : names) work_write(&fixture, name, "one\n");
    CHECK(symlink("same.txt", work_path(&fixture, "link")) == 0);
    CHECK(symlink("same.txt", work_path(&fixture, "link-changed")) == 0);
    git(&fixture, "add -f . && git commit -q -m first");
    // In the base and on disk, not in the index: compared by content, whatever the ignore rules say.
    git(&fixture,
        "rm -q -r --cached same.txt changed.txt removed.txt kept.ignored changed.ignored directory left link link-changed");
    work_write(&fixture, "changed.txt", "two\n");
    work_write(&fixture, "changed.ignored", "two\n");
    work_write(&fixture, "directory/changed.txt", "two\n");
    work_write(&fixture, "directory/untracked.txt", "new\n");
    work_remove(&fixture, "removed.txt");
    work_remove(&fixture, "link-changed");
    CHECK(symlink("changed.txt", work_path(&fixture, "link-changed")) == 0);
    // In the index, not in the base.
    work_write(&fixture, "added.txt", "new\n");
    work_write(&fixture, "added-then-removed.txt", "new\n");
    git(&fixture, "add added.txt added-then-removed.txt");
    work_remove(&fixture, "added-then-removed.txt");

    GitChangedFiles changed_files = {};
    EXPECT_LIST(
        &fixture, "HEAD", &changed_files,
        "A added.txt\nM changed.ignored\nM changed.txt\nM directory/changed.txt\nU directory/untracked.txt\nM link-changed\n"
        "R removed.txt\n");
    CHECK(changed_files.hashed_size == 7 * 4 + 8 + 11);
    check_against_git(&fixture, "HEAD", &changed_files, "base and index differ", 0, 0);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Another branch as the base, no base commit, and a repository that has no index yet.
static void test_bases() {
    Fixture fixture = fixture_create();
    GitChangedFiles changed_files = {};
    work_write(&fixture, "first.txt", "one\n");
    work_write(&fixture, "directory/second.txt", "one\n");
    EXPECT_LIST(&fixture, nullptr, &changed_files, "U directory/second.txt\nU first.txt\n");
    CHECK(changed_files.index_fingerprint == 0);
    check_against_git(&fixture, nullptr, &changed_files, "no index", 0, 0);

    git(&fixture, "add . && git commit -q -m first && git checkout -q -b feature");
    work_write(&fixture, "first.txt", "two\n");
    work_write(&fixture, "feature.txt", "feature\n");
    git(&fixture, "rm -q directory/second.txt && git add . && git commit -q -m feature");
    work_write(&fixture, "untracked.txt", "new\n");
    EXPECT_LIST(&fixture, "HEAD", &changed_files, "U untracked.txt\n");
    EXPECT_LIST(&fixture, "main", &changed_files, "R directory/second.txt\nA feature.txt\nM first.txt\nU untracked.txt\n");
    CHECK(changed_files.hashed_size == 0);
    check_against_git(&fixture, "main", &changed_files, "another branch", 0, 0);
    EXPECT_LIST(&fixture, nullptr, &changed_files, "A feature.txt\nA first.txt\nU untracked.txt\n");
    check_against_git(&fixture, nullptr, &changed_files, "no base", 0, 0);
    // The base holds what the index dropped, and the disk holds it again.
    work_write(&fixture, "directory/second.txt", "one\n");
    work_set_times(&fixture, "directory/second.txt", 60);
    EXPECT_LIST(&fixture, "main", &changed_files, "A feature.txt\nM first.txt\nU untracked.txt\n");
    CHECK(changed_files.hashed_size == 4);
    EXPECT_LIST(&fixture, "main", &changed_files, "A feature.txt\nM first.txt\nU untracked.txt\n");
    CHECK(changed_files.hashed_size == 0);
    check_against_git(&fixture, "main", &changed_files, "another branch with a file of the base", 0, 0);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Rule 5: unresolved merges.
static void test_conflicts() {
    Fixture fixture = fixture_create();
    const char *names[] = {"both.txt", "theirs-removed.txt", "ours-removed.txt", "clean.txt", "directory/both.txt"};
    for (const char *name : names) work_write(&fixture, name, "one\n");
    git(&fixture, "add . && git commit -q -m first && git checkout -q -b other");
    work_write(&fixture, "both.txt", "theirs\n");
    work_write(&fixture, "directory/both.txt", "theirs\n");
    work_write(&fixture, "ours-removed.txt", "theirs\n");
    work_write(&fixture, "clean.txt", "theirs\n");
    work_write(&fixture, "both-added.txt", "theirs\n");
    git(&fixture, "rm -q theirs-removed.txt && git add . && git commit -q -m theirs && git checkout -q main");
    work_write(&fixture, "both.txt", "ours\n");
    work_write(&fixture, "directory/both.txt", "ours\n");
    work_write(&fixture, "theirs-removed.txt", "ours\n");
    work_write(&fixture, "both-added.txt", "ours\n");
    git(&fixture, "rm -q ours-removed.txt && git add . && git commit -q -m ours");
    CHECK(test_git_status(&fixture.scratch, fixture.work_tree_path, "git merge -q other") != 0);

    GitChangedFiles changed_files = {};
    EXPECT_LIST(
        &fixture, "HEAD", &changed_files,
        "C both-added.txt\nC both.txt\nM clean.txt\nC directory/both.txt\nC ours-removed.txt\nC theirs-removed.txt\n");
    check_against_git(&fixture, "HEAD", &changed_files, "conflicts", 0, 0);
    check_against_git(&fixture, "other", &changed_files, "conflicts against the other branch", 0, 0);
    check_against_git(&fixture, nullptr, &changed_files, "conflicts without base", 0, 0);
    // A conflicted path is listed whatever the disk holds.
    work_remove(&fixture, "both.txt");
    work_remove(&fixture, "directory/both.txt");
    rmdir(work_path(&fixture, "directory"));
    EXPECT_LIST(
        &fixture, "HEAD", &changed_files,
        "C both-added.txt\nC both.txt\nM clean.txt\nC directory/both.txt\nC ours-removed.txt\nC theirs-removed.txt\n");
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Rule 7: submodules, nested repositories and ".git" entries.
static void test_submodules_and_nested_repositories() {
    Fixture fixture = fixture_create();
    test_git_run(
        &fixture.arena, fixture.root_path,
        "git init -q -b main library && cd library && echo one > inside.txt && git add . && git commit -q -m library");
    work_write(&fixture, ".gitignore", "ignored-nested/\n");
    work_write(&fixture, "top.txt", "one\n");
    work_write(&fixture, "tracked-directory/file.txt", "one\n");
    git(&fixture, "-c protocol.file.allow=always submodule --quiet add ../library module");
    git(&fixture, "-c protocol.file.allow=always submodule --quiet add ../library module-moved");
    git(&fixture, "-c protocol.file.allow=always submodule --quiet add ../library module-removed");
    git(&fixture, "add . && git commit -q -m first");
    GitChangedFiles changed_files = {};
    EXPECT_LIST(&fixture, "HEAD", &changed_files, "");

    // What happens inside a submodule is not looked at; only the object id in the index counts.
    work_write(&fixture, "module/inside.txt", "changed inside\n");
    work_write(&fixture, "module/untracked-inside.txt", "new\n");
    test_git_run(&fixture.arena, fixture.root_path,
                 "cd work/module && git commit -q -a -m inside && cd ../module-moved && echo two > inside.txt && git commit "
                 "-q -a -m moved");
    git(&fixture, "add module-moved");
    test_git_run(&fixture.arena, fixture.root_path, "rm -rf work/module-removed");
    work_write(&fixture, "module-added/inside.txt", "one\n");
    test_git_run(&fixture.arena, fixture.root_path,
                 "cd work/module-added && git init -q -b main && git add . && git commit -q -m added");
    git(&fixture, "add module-added");
    // Nested repositories that the index does not hold are one item each, unless ignored.
    work_write(&fixture, "nested/inside.txt", "one\n");
    work_write(&fixture, "ignored-nested/inside.txt", "one\n");
    work_write(&fixture, "plain/deep/nested/inside.txt", "one\n");
    work_write(&fixture, "plain/file.txt", "one\n");
    test_git_run(
        &fixture.arena, fixture.root_path,
        "for d in work/nested work/ignored-nested work/plain/deep/nested; do (cd $d && git init -q -b main && git add . && "
        "git commit -q -m nested) || exit 1; done");
    EXPECT_LIST(&fixture, "HEAD", &changed_files,
                "A module-added\nM module-moved\nR module-removed\nD nested/\nD plain/deep/nested/\nU plain/file.txt\n");
    CHECK(changed_files.hashed_size == 0);
    check_against_git(&fixture, "HEAD", &changed_files, "submodules", 0, 0);
    check_against_git(&fixture, nullptr, &changed_files, "submodules without base", 0, 0);

    // A tracked directory that holds a ".git" entry is not entered: its files belong elsewhere.
    work_write(&fixture, "tracked-directory/file.txt", "changed\n");
    work_write(&fixture, "tracked-directory/untracked.txt", "new\n");
    work_write(&fixture, "tracked-directory/.git", "gitdir: nowhere\n");
    // A submodule that became a file, and a file where the base has a submodule.
    test_git_run(&fixture.arena, fixture.root_path, "rm -rf work/module && echo file > work/module");
    EXPECT_LIST(
        &fixture, "HEAD", &changed_files,
        "M module\nA module-added\nM module-moved\nR module-removed\nD nested/\nD plain/deep/nested/\nU plain/file.txt\n");
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Rule 10: symbolic links are compared as links and never followed.
static void test_symbolic_links() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "target/a.txt", "one\n");
    work_write(&fixture, "target/b.txt", "one\n");
    work_write(&fixture, "directory/a.txt", "one\n");
    work_write(&fixture, "directory/b.txt", "one\n");
    work_write(&fixture, "file-to-link.txt", "target/a.txt");
    work_write(&fixture, "outside.txt", "one\n");
    CHECK(symlink("target/a.txt", work_path(&fixture, "link-kept")) == 0);
    CHECK(symlink("target/a.txt", work_path(&fixture, "link-changed")) == 0);
    CHECK(symlink("target/a.txt", work_path(&fixture, "link-to-file")) == 0);
    CHECK(symlink("target", work_path(&fixture, "link-to-directory")) == 0);
    CHECK(symlink("nowhere", work_path(&fixture, "link-dangling")) == 0);
    git(&fixture, "add . && git commit -q -m first");

    work_remove(&fixture, "link-changed");
    CHECK(symlink("target/b.txt", work_path(&fixture, "link-changed")) == 0);
    work_remove(&fixture, "link-to-file");
    work_write(&fixture, "link-to-file", "target/a.txt");
    work_remove(&fixture, "file-to-link.txt");
    CHECK(symlink("target/a.txt", work_path(&fixture, "file-to-link.txt")) == 0);
    // A directory replaced by a link to a directory with the same files: the files are gone.
    work_remove(&fixture, "directory/a.txt");
    work_remove(&fixture, "directory/b.txt");
    rmdir(work_path(&fixture, "directory"));
    CHECK(symlink("target", work_path(&fixture, "directory")) == 0);
    work_write(&fixture, "target/new.txt", "new\n");
    CHECK(symlink("../outside.txt", work_path(&fixture, "target/link-new")) == 0);
    // A link to a directory far above the work tree, which holds the work tree itself.
    CHECK(symlink((const char *)fixture.root_path.data, work_path(&fixture, "link-to-root")) == 0);

    GitChangedFiles changed_files = {};
    EXPECT_LIST(&fixture, "HEAD", &changed_files,
                "U directory\nR directory/a.txt\nR directory/b.txt\nM file-to-link.txt\nM link-changed\nM link-to-file\nU "
                "link-to-root\n"
                "U target/link-new\nU target/new.txt\n");
    check_against_git(&fixture, "HEAD", &changed_files, "symbolic links", 0, 0);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Files that became directories, directories that became files, and things that are neither.
static void test_kind_changes() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "file-to-directory", "one\n");
    work_write(&fixture, "file-to-directory.txt", "one\n");
    work_write(&fixture, "file-to-empty-directory", "one\n");
    work_write(&fixture, "directory-to-file/a.txt", "one\n");
    work_write(&fixture, "directory-to-file/deep/b.txt", "one\n");
    work_write(&fixture, "directory-to-file.txt", "one\n");
    work_write(&fixture, "file-to-pipe", "one\n");
    work_write(&fixture, "file-to-socket", "one\n");
    git(&fixture, "add . && git commit -q -m first");
    work_write(&fixture, "added-to-directory", "one\n");
    work_write(&fixture, "added-to-pipe", "one\n");
    git(&fixture, "add added-to-directory added-to-pipe");

    work_remove(&fixture, "file-to-directory");
    work_write(&fixture, "file-to-directory/inside.txt", "new\n");
    work_remove(&fixture, "file-to-empty-directory");
    mkdir(work_path(&fixture, "file-to-empty-directory"), 0755);
    work_remove(&fixture, "added-to-directory");
    work_write(&fixture, "added-to-directory/inside.txt", "new\n");
    test_git_run(&fixture.arena, fixture.root_path, "rm -rf work/directory-to-file && echo file > work/directory-to-file");
    work_remove(&fixture, "file-to-pipe");
    CHECK(mkfifo(work_path(&fixture, "file-to-pipe"), 0644) == 0);
    work_remove(&fixture, "added-to-pipe");
    CHECK(mkfifo(work_path(&fixture, "added-to-pipe"), 0644) == 0);
    CHECK(mkfifo(work_path(&fixture, "untracked-pipe"), 0644) == 0);
    work_remove(&fixture, "file-to-socket");
    // The path of a socket is short by its nature: bind it relative to its directory.
    int32_t socket_descriptor = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    strlcpy(address.sun_path, "file-to-socket", sizeof(address.sun_path));
    int32_t directory_descriptor = open(".", O_RDONLY);
    CHECK(chdir((const char *)fixture.work_tree_path.data) == 0);
    CHECK(bind(socket_descriptor, (const struct sockaddr *)&address, sizeof(address)) == 0);
    CHECK(fchdir(directory_descriptor) == 0);
    close(directory_descriptor);

    GitChangedFiles changed_files = {};
    EXPECT_LIST(
        &fixture, "HEAD", &changed_files,
        "U added-to-directory/inside.txt\nU directory-to-file\nR directory-to-file/a.txt\nR directory-to-file/deep/b.txt\n"
        "M file-to-directory\nU file-to-directory/inside.txt\nM file-to-empty-directory\nM file-to-pipe\nM "
        "file-to-socket\n");
    close(socket_descriptor);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Rule 9: names the file system lists decomposed are the precomposed names of the index.
static void test_decomposed_names() {
    Fixture fixture = fixture_create();
    // "décomposé.txt" and "répertoire" with the accents as combining characters, as HFS+ lists them.
    work_write(&fixture,
               "de\xcc\x81"
               "compose\xcc\x81.txt",
               "one\n");
    work_write(&fixture, "change\xcc\x81.txt", "one\n");
    work_write(&fixture, "re\xcc\x81pertoire/inte\xcc\x81rieur.txt", "one\n");
    git(&fixture, "add . && git commit -q -m first");
    work_write(&fixture, "change\xcc\x81.txt", "two\n");
    work_write(&fixture, "nouve\xcc\x81.txt", "new\n");
    work_write(&fixture, "re\xcc\x81pertoire/ajoute\xcc\x81.txt", "new\n");
    work_write(&fixture, "cre\xcc\x81\xcc\x81/dedans.txt", "new\n");

    GitChangedFiles changed_files = {};
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    CHECK(run.repository.is_precomposing_unicode);
    bool is_case_insensitive = run.repository.is_case_insensitive;
    run_list(&run, &changed_files);
    const char *expected_lines =
        "M chang\xc3\xa9.txt\nU cr\xc3\xa9\xcc\x81/dedans.txt\nU nouv\xc3\xa9.txt\nU r\xc3\xa9pertoire/ajout\xc3\xa9.txt\n";
    CHECK_LIST(&changed_files, &run, expected_lines);
    run_close(&run);
    check_against_git(&fixture, "HEAD", &changed_files, "decomposed names", 0, 0);

    // A repository that does not precompose finds its files through lstat() and their inodes.
    git(&fixture, "config core.precomposeunicode false");
    if (is_case_insensitive) {
        EXPECT_LIST(&fixture, "HEAD", &changed_files,
                    "M chang\xc3\xa9.txt\nU cre\xcc\x81\xcc\x81/dedans.txt\nU nouve\xcc\x81.txt\nU "
                    "r\xc3\xa9pertoire/ajoute\xcc\x81.txt\n");
    } else {
        printf("  (the file system is case-sensitive: decomposed names without precomposing are not tested)\n");
    }
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Rule 9: a file whose name changed only in case is still the tracked file.
static void test_case_insensitive_rename() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "File.txt", "one\n");
    work_write(&fixture, "Changed.txt", "one\n");
    work_write(&fixture, "Folder/Inner.txt", "one\n");
    work_write(&fixture, "Folder/deep/x.txt", "one\n");
    work_write(&fixture, "gone.txt", "one\n");
    work_write(&fixture, "linked.txt", "one\n");
    work_write(&fixture, "Renamed.txt", "one\n");
    git(&fixture, "add . && git commit -q -m first");
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    bool is_case_insensitive = run.repository.is_case_insensitive;
    run_close(&run);
    struct stat status;
    CHECK((lstat(work_path(&fixture, "FILE.TXT"), &status) == 0) == is_case_insensitive);
    if (!is_case_insensitive) {
        printf("  (the file system is case-sensitive: renames that change only the case are not tested)\n");
        fixture_destroy(&fixture);
        return;
    }
    CHECK(rename(work_path(&fixture, "File.txt"), work_path(&fixture, "file.txt")) == 0);
    CHECK(rename(work_path(&fixture, "Changed.txt"), work_path(&fixture, "CHANGED.TXT")) == 0);
    CHECK(rename(work_path(&fixture, "Folder"), work_path(&fixture, "folder")) == 0);
    CHECK(rename(work_path(&fixture, "folder/Inner.txt"), work_path(&fixture, "folder/INNER.txt")) == 0);
    work_write(&fixture, "CHANGED.TXT", "two\n");
    work_write(&fixture, "folder/new.txt", "new\n");
    // A removed file next to an untracked one, and an untracked hard link to a tracked file: no inode is shared by mistake.
    work_remove(&fixture, "gone.txt");
    work_write(&fixture, "other.txt", "new\n");
    CHECK(link(work_path(&fixture, "linked.txt"), work_path(&fixture, "second-name.txt")) == 0);
    // A renamed file with a hard link whose name sorts first: the tracked file is the one with its name.
    CHECK(rename(work_path(&fixture, "Renamed.txt"), work_path(&fixture, "renamed.txt")) == 0);
    CHECK(link(work_path(&fixture, "renamed.txt"), work_path(&fixture, "a-link.txt")) == 0);

    GitChangedFiles changed_files = {};
    EXPECT_LIST(&fixture, "HEAD", &changed_files,
                "M Changed.txt\nU Folder/new.txt\nU a-link.txt\nR gone.txt\nU other.txt\nU second-name.txt\n");
    // git reports the untracked file below the directory as the disk spells it.
    String untracked = git(&fixture, "ls-files --others --exclude-standard");
    CHECK(string_equals(untracked, string_literal("a-link.txt\nfolder/new.txt\nother.txt\nsecond-name.txt")));
    String tracked_changes = git(&fixture, "diff --name-status HEAD");
    CHECK(string_equals(tracked_changes, string_literal("M\tChanged.txt\nD\tgone.txt")));

    // A run for one directory finds it under the name of the index as well.
    arena_rewind(&fixture.scratch, 0);
    run_open(&fixture, "HEAD", &run);
    run.request.directory_path = string_literal("Folder");
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "U Folder/new.txt\n");
    run.request.directory_path = string_literal("Folder/deep");
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "");
    run.request.directory_path = string_literal("Changed.txt");
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "M Changed.txt\n");
    run_close(&run);

    // With core.ignorecase off the inodes are not looked at: the renamed files are present under
    // the names of the index and untracked under their own.
    git(&fixture, "config core.ignorecase false");
    EXPECT_LIST(
        &fixture, "HEAD", &changed_files,
        "U CHANGED.TXT\nM Changed.txt\nU a-link.txt\nU file.txt\nU folder/INNER.txt\nU folder/deep/x.txt\nU folder/new.txt\n"
        "R gone.txt\nU other.txt\nU renamed.txt\nU second-name.txt\n");
    check_against_git(&fixture, "HEAD", &changed_files, "case-insensitive file system without core.ignorecase", 0, 0);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// directory_path restricts a run to one directory.
static void test_directory_path() {
    Fixture fixture = fixture_create();
    work_write(&fixture, ".gitignore", "/build/\n");
    work_write(&fixture, "top.txt", "one\n");
    work_write(&fixture, "source/a.txt", "one\n");
    work_write(&fixture, "source/deep/b.txt", "one\n");
    work_write(&fixture, "source/deep/c.txt", "one\n");
    work_write(&fixture, "source-other/x.txt", "one\n");
    work_write(&fixture, "build/tracked.txt", "one\n");
    git(&fixture, "add -f . && git commit -q -m first");
    work_write(&fixture, "top.txt", "two\n");
    work_write(&fixture, "source/a.txt", "two\n");
    work_write(&fixture, "source/new.txt", "new\n");
    work_write(&fixture, "source/deep/c.txt", "two\n");
    work_write(&fixture, "source-other/x.txt", "two\n");
    work_write(&fixture, "build/tracked.txt", "two\n");
    work_write(&fixture, "build/output/o.txt", "ignored\n");
    work_remove(&fixture, "source/deep/b.txt");
    work_write_numbered(&fixture, "big/file", ".txt", GIT_UNTRACKED_DIRECTORY_FILE_LIMIT);
    work_write(&fixture, "big/sub/one.txt", "new\n");
    work_write(&fixture, "big/sub/two.txt", "new\n");
    work_write(&fixture, "nested/inside.txt", "new\n");
    test_git_run(&fixture.arena, fixture.root_path, "cd work/nested && git init -q -b main");

    struct Case {
        const char *directory_path;
        GitResult result;
        const char *expected_lines;
    };
    const Case cases[] = {
        {"source", GitResult::Ok, "M source/a.txt\nR source/deep/b.txt\nM source/deep/c.txt\nU source/new.txt\n"},
        {"source/deep", GitResult::Ok, "R source/deep/b.txt\nM source/deep/c.txt\n"},
        {"source-other", GitResult::Ok, "M source-other/x.txt\n"},
        {"build", GitResult::Ok, "M build/tracked.txt\n"},
        {"build/output", GitResult::Ok, ""},
        {"big", GitResult::Ok, "D big/\n"},
        {"big/sub", GitResult::Ok, "U big/sub/one.txt\nU big/sub/two.txt\n"},
        {"nested", GitResult::Ok, "D nested/\n"},
        {"nested/deeper", GitResult::Ok, ""},
        {"top.txt", GitResult::Ok, "M top.txt\n"},
        {"top.txt/below", GitResult::Ok, ""},
        {"source/new.txt", GitResult::Ok, "U source/new.txt\n"},
        {"missing", GitResult::Ok, ""},
        {"missing/deeper", GitResult::Ok, ""},
        {".git", GitResult::Ok, ""},
        {"source/", GitResult::NotFound, ""},
        {"/source", GitResult::NotFound, ""},
        {"source//deep", GitResult::NotFound, ""},
        {"..", GitResult::NotFound, ""},
        {"source/../source", GitResult::NotFound, ""},
        {".", GitResult::NotFound, ""},
        {"source/./deep", GitResult::NotFound, ""},
    };
    GitChangedFiles changed_files = {};
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    for (const Case &test_case : cases) {
        run.request.directory_path = string_from_c_string(test_case.directory_path);
        run_list(&run, &changed_files);
        CHECK(run.result == test_case.result);
        if (run.result != test_case.result)
            fprintf(stderr, "  directory_path %s: result %d\n", test_case.directory_path, (int)run.result);
        if (run.result == GitResult::Ok) {
            CHECK_LIST(&changed_files, &run, test_case.expected_lines);
        } else {
            CHECK(changed_files.count == 0 && changed_files.items == nullptr);
        }
    }
    // A removed directory is still a directory of the base.
    test_git_run(&fixture.arena, fixture.root_path, "rm -rf work/source");
    run.request.directory_path = string_literal("source/deep");
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "R source/deep/b.txt\nR source/deep/c.txt\n");
    run.request.directory_path = String{(const uint8_t *)"source\0deep", 11};
    run_list(&run, &changed_files);
    CHECK(run.result == GitResult::NotFound);
    run_close(&run);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Names that sort between a directory's name and the paths below it, and names no file system here holds.
static void test_unusual_names() {
    Fixture fixture = fixture_create();
    const char *paths[] = {"a/x.txt", "a!",          "a.b",       "a-b/x.txt",      "a0",        "a/b/y.txt",
                           "a/b.txt", "a/b!/z.txt",  "a/b-/z",    "a/b0",           "A/x.txt.x", "b",
                           "b.txt/c", "b.txt.d",     " ",         "  /  ",          "-dash",     "*star",
                           "q?",      "back\\slash", "new\nline", "tab\tcharacter", "\x01",      "caf\xc3\xa9"};
    for (const char *path : paths) work_write(&fixture, path, "one\n");
    git(&fixture, "add . && git commit -q -m first");
    for (uint32_t path_index = 0; path_index < sizeof(paths) / sizeof(paths[0]); path_index += 1) {
        if (path_index % 3 == 0) work_write(&fixture, paths[path_index], "two\n");
        if (path_index % 3 == 1) work_remove(&fixture, paths[path_index]);
        char untracked_path[128];
        snprintf(untracked_path, sizeof(untracked_path), "%s.new", paths[path_index]);
        work_write(&fixture, untracked_path, "new\n");
    }
    GitChangedFiles changed_files = {};
    bool is_equal = check_against_git(&fixture, "HEAD", &changed_files, "unusual names", 0, 0);
    CHECK(is_equal && changed_files.count > 30);

    // Paths the index holds that the file system refuses: bytes that are not UTF-8, and a name longer than any.
    String id = git(&fixture, "hash-object -w --stdin <<< content");
    char long_name[400];
    memset(long_name, 'n', sizeof(long_name));
    long_name[sizeof(long_name) - 1] = 0;
    git(&fixture,
        "update-index --add --cacheinfo 100644,%.*s,$'bad\\xff.txt' --cacheinfo 100644,%.*s,$'a/\\xc3(/x' --cacheinfo "
        "100644,%.*s,%s",
        (int)id.size, (const char *)id.data, (int)id.size, (const char *)id.data, (int)id.size, (const char *)id.data,
        long_name);
    is_equal = check_against_git(&fixture, "HEAD", &changed_files, "names no file system holds, in the index", 0, 0);
    CHECK(is_equal);
    git(&fixture, "commit -q -m second");
    is_equal = check_against_git(&fixture, "HEAD", &changed_files, "names no file system holds, in the base", 0, 0);
    CHECK(is_equal);
    uint32_t removed_count = 0;
    for (uint32_t item_index = 0; item_index < changed_files.count; item_index += 1) {
        const GitChangedFile *item = &changed_files.items[item_index];
        if (string_equals(item->path, string_literal("bad\xff.txt")) ||
            string_equals(item->path, string_literal("a/\xc3(/x")) ||
            string_equals(item->path, string_from_c_string(long_name))) {
            CHECK(item->kind == GitChangeKind::Removed && !item->is_unverified);
            removed_count += 1;
        }
    }
    CHECK(removed_count == 3);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// index.lock, an index that cannot be read, and a work tree that is not there.
static void test_index_lock_and_failures() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "a.txt", "one\n");
    work_write(&fixture, "directory/b.txt", "one\n");
    git(&fixture, "add . && git commit -q -m first");
    work_write(&fixture, "a.txt", "two\n");
    work_set_times(&fixture, "a.txt", 60);
    GitChangedFiles changed_files = {};
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    work_write(&fixture, ".git/index.lock", "");
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "M a.txt\n");
    CHECK(changed_files.has_seen_index_lock && changed_files.index_fingerprint == git_index_fingerprint(&run.repository));
    work_remove(&fixture, ".git/index.lock");
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "M a.txt\n");
    CHECK(!changed_files.has_seen_index_lock && changed_files.hashed_size == 0);

    // A failed run leaves an empty list and keeps what was hashed.
    String index_content = {};
    test_file_read(string_from_c_string(work_path(&fixture, ".git/index")), &fixture.scratch, &index_content);
    CHECK(index_content.size > 40);
    work_write(&fixture, string_literal(".git/index"), string_slice(index_content, 0, index_content.size - 7));
    run_list(&run, &changed_files);
    CHECK(run.result == GitResult::Corrupt && changed_files.count == 0 && changed_files.items == nullptr);
    CHECK(!changed_files.is_truncated && changed_files.index_fingerprint == 0 && changed_files.hashed_files.count == 1);
    work_write(&fixture, string_literal(".git/index"), index_content);
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "M a.txt\n");
    CHECK(changed_files.hashed_size == 0);

    // The work tree moved away: nothing can be said about its files.
    String moved_path = path_join(fixture.root_path, string_literal("moved"), &fixture.scratch);
    CHECK(rename((const char *)fixture.work_tree_path.data, (const char *)moved_path.data) == 0);
    run_list(&run, &changed_files);
    CHECK(run.result == GitResult::SystemError && changed_files.count == 0 && changed_files.items == nullptr);
    CHECK(rename((const char *)moved_path.data, (const char *)fixture.work_tree_path.data) == 0);
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "M a.txt\n");
    run_close(&run);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Files and directories that may not be read.
static void test_unreadable() {
    if (geteuid() == 0) {
        printf("  (running as root: permissions are not tested)\n");
        return;
    }
    Fixture fixture = fixture_create();
    work_write(&fixture, "readable.txt", "one\n");
    work_write(&fixture, "unreadable.txt", "one\n");
    work_write(&fixture, "tracked-directory/b.txt", "one\n");
    git(&fixture, "add . && git commit -q -m first");
    work_write(&fixture, "unreadable.txt", "one\n");
    work_set_times(&fixture, "unreadable.txt", 60);
    CHECK(chmod(work_path(&fixture, "unreadable.txt"), 0) == 0);
    work_write(&fixture, "untracked-directory/inside.txt", "new\n");
    work_write(&fixture, "untracked-directory/closed/inside.txt", "new\n");
    CHECK(chmod(work_path(&fixture, "untracked-directory/closed"), 0) == 0);
    GitChangedFiles changed_files = {};
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "V unreadable.txt\nU untracked-directory/inside.txt\n");
    CHECK(changed_files.hashed_files.count == 0);
    // A directory with tracked files that cannot be listed leaves nothing to say about them.
    CHECK(chmod(work_path(&fixture, "tracked-directory"), 0) == 0);
    run_list(&run, &changed_files);
    CHECK(run.result == GitResult::SystemError && changed_files.count == 0);
    CHECK(chmod(work_path(&fixture, "tracked-directory"), 0755) == 0);
    CHECK(chmod(work_path(&fixture, "unreadable.txt"), 0644) == 0);
    run_list(&run, &changed_files);
    CHECK_LIST(&changed_files, &run, "U untracked-directory/inside.txt\n");
    run_close(&run);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// A base that no repository made: names that would lead out of the work tree or into ".git",
// paths that are not in the order the contract asks for, and a path nested deeper than any
// directory can be.
static void test_hostile_base() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "a.txt", "one\n");
    work_write(&fixture, "directory/b.txt", "one\n");
    git(&fixture, "add . && git commit -q -m first");
    String outside_path = path_join(fixture.root_path, string_literal("outside.txt"), &fixture.arena);
    CHECK(test_file_write(outside_path, string_literal("outside\n")));

    const char *hostile_paths[] = {"../outside.txt",
                                   "..",
                                   ".",
                                   "./a.txt",
                                   ".git/HEAD",
                                   ".GIT/config",
                                   "/etc/passwd",
                                   "a.txt/../a.txt",
                                   "directory/../../outside.txt",
                                   "directory//b.txt",
                                   "directory/.git/x",
                                   "directory/",
                                   "",
                                   "/",
                                   "directory/./b.txt"};
    constexpr uint32_t HOSTILE_COUNT = sizeof(hostile_paths) / sizeof(hostile_paths[0]);
    GitTreeFile base_files[HOSTILE_COUNT + 2] = {};
    String sorted_paths[HOSTILE_COUNT] = {};
    uint32_t indices[HOSTILE_COUNT] = {};
    for (uint32_t path_index = 0; path_index < HOSTILE_COUNT; path_index += 1) {
        sorted_paths[path_index] = string_from_c_string(hostile_paths[path_index]);
        indices[path_index] = path_index;
    }
    sort_strings(sorted_paths, indices, HOSTILE_COUNT);
    for (uint32_t path_index = 0; path_index < HOSTILE_COUNT; path_index += 1) {
        base_files[path_index].path = sorted_paths[indices[path_index]];
        base_files[path_index].mode = GIT_MODE_FILE;
        base_files[path_index].id.bytes[0] = (uint8_t)(path_index + 1);
    }
    GitChangedFiles changed_files = {};
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, nullptr, &run);
    run.request.base_files = base_files;
    run.request.base_file_count = HOSTILE_COUNT;
    run_list(&run, &changed_files);
    CHECK(run.result == GitResult::Ok && changed_files.hashed_size == 0);
    CHECK(changed_files.count == 2);
    if (changed_files.count == 2) {
        CHECK(string_equals(changed_files.items[0].path, string_literal("a.txt")) &&
              changed_files.items[0].kind == GitChangeKind::Added);
        CHECK(string_equals(changed_files.items[1].path, string_literal("directory/b.txt")));
    }

    // The same paths with a zero byte in a name, and in an order no tree has.
    base_files[HOSTILE_COUNT].path = String{(const uint8_t *)"a.txt\0x", 7};
    base_files[HOSTILE_COUNT + 1].path = string_literal("a.txt");
    run.request.base_file_count = HOSTILE_COUNT + 2;
    for (uint32_t round = 0; round < 50; round += 1) {
        uint64_t random_state = 0xBA5E0000 + round;
        for (uint32_t path_index = HOSTILE_COUNT + 1; path_index > 0; path_index -= 1) {
            uint32_t other_index = (uint32_t)(random_next(&random_state) % (path_index + 1));
            GitTreeFile swapped = base_files[path_index];
            base_files[path_index] = base_files[other_index];
            base_files[other_index] = swapped;
        }
        // Out of order the paths are not found where the walk looks for them, so the list is
        // not a meaningful one. What must hold: the run ends, and no name led out of the work tree.
        run_list(&run, &changed_files);
        CHECK(run.result == GitResult::Ok && changed_files.count <= HOSTILE_COUNT + 4 && changed_files.hashed_size <= 8);
    }
    String outside_content = {};
    test_file_read(outside_path, &fixture.scratch, &outside_content);
    CHECK(string_equals(outside_content, string_literal("outside\n")));

    // One path of very many directories: every level is a step of the walk, none a recursion.
    uint32_t depth = memory_is_guarded() ? 20000 : 300000;
    uint8_t *deep_path = arena_allocate(&fixture.arena, 2 * (uint64_t)depth + 8, 1);
    for (uint32_t level = 0; level < depth; level += 1) memcpy(deep_path + 2 * (uint64_t)level, "d/", 2);
    memcpy(deep_path + 2 * (uint64_t)depth, "f.txt", 5);
    base_files[0] = {};
    base_files[0].path = String{deep_path, 2 * (uint64_t)depth + 5};
    base_files[0].mode = GIT_MODE_FILE;
    run.request.base_file_count = 1;
    TestTimes start_times = test_times_now();
    run_list(&run, &changed_files);
    TestTimes elapsed_times = test_times_since(start_times);
    uint64_t elapsed_time = elapsed_times.clock_nanoseconds;
    CHECK(run.result == GitResult::Ok && changed_files.count == 3);
    if (changed_files.count == 3) {
        CHECK(string_equals(changed_files.items[1].path, base_files[0].path) &&
              changed_files.items[1].kind == GitChangeKind::Removed);
    }
    printf("  a base path of %u nested directories: %.1f ms\n", depth, (double)elapsed_time / 1e6);
    CHECK(elapsed_times.thread_nanoseconds < 60ull * 1000000000);
    run_close(&run);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

// Directories nested on disk until their path is longer than the system takes.
static void test_deep_directories() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "a.txt", "one\n");
    git(&fixture, "add . && git commit -q -m first");
    int32_t descriptor = open((const char *)fixture.work_tree_path.data, O_RDONLY | O_DIRECTORY);
    CHECK(descriptor >= 0);
    uint32_t depth = 0;
    uint32_t file_count = 0;
    for (; depth < 400 && descriptor >= 0; depth += 1) {
        int32_t file_descriptor = openat(descriptor, "file.txt", O_WRONLY | O_CREAT, 0644);
        if (file_descriptor >= 0) {
            file_count += 1;
            close(file_descriptor);
        }
        if (mkdirat(descriptor, "deeper", 0755) != 0) break;
        int32_t next_descriptor = openat(descriptor, "deeper", O_RDONLY | O_DIRECTORY);
        close(descriptor);
        descriptor = next_descriptor;
    }
    if (descriptor >= 0) close(descriptor);
    CHECK(depth == 400 && file_count == 400);
    GitChangedFiles changed_files = {};
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    run_list(&run, &changed_files);
    // What lies deeper than a path can reach is not seen, as no program could open it by its path.
    CHECK(run.result == GitResult::Ok && changed_files.count >= 100 && changed_files.count < 400);
    for (uint32_t item_index = 0; item_index < changed_files.count; item_index += 1) {
        CHECK(changed_files.items[item_index].kind == GitChangeKind::Untracked);
    }
    changed_files_check_invariants(&changed_files, &run);
    printf("  400 nested directories on disk: %u files listed\n", changed_files.count);
    run_close(&run);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

static const char *const RANDOM_DIRECTORIES[] = {"", "", "a/", "a.b/", "a-b/", "a/b/", "a/a0/", "d/", "d/e/", "a/b/c.txt/"};
static const char *const RANDOM_NAMES[] = {"a", "a.b", "a0", "b", "c.txt", "d", "e.log", "f.txt", "a!", "g.txt"};
static const char *const RANDOM_FREQUENT_PATHS[] = {"c.txt", "a/b/c.txt", "a/b/d",     "a.b", "d/e.log", "a-b/c.txt",
                                                    "f.txt", "a/a0/b",    "d/e/f.txt", "a0",  "a/c.txt", "a!"};
static const char *const RANDOM_CONTENTS[] = {
    "one\n", "two\n", "one\ntwo\n", "one\r\ntwo\r\n", "three\nfour\nfive\n", "", "no newline", "three\r\nfour\r\nfive\r\n"};
static const char *const RANDOM_PATTERNS[] = {"*.log", "/a/",   "a.b/",   "!e.log", "d",     "/d/e/",
                                              "a0",    "*.txt", "!f.txt", "b/",     "bulk*/"};
// The targets of symbolic links. None leads further than one directory above its link, and links are
// made in directories that are no links themselves (random_clear_path), so whatever a link names
// lies in the root of the fixture. "<root>" stands for the path of that root.
static const char *const RANDOM_TARGETS[] = {"c.txt", "a", "../a", "nowhere", "d", "a/b", "<root>"};
static const char *const RANDOM_BASES[] = {"HEAD", "HEAD", "HEAD", nullptr, "base0", "base1", "base2", "HEAD~1"};

template <uint64_t N> static const char *random_choice(uint64_t *random_state, const char *const (&choices)[N]) {
    return choices[random_next(random_state) % N];
}

struct RandomWalkState {
    Fixture *fixture;
    uint64_t random_state;
    char operation[512]; // the last one, for a failure report
    char path[128];
};

// Most operations go to a few paths, so that they meet each other.
static void random_pick_path(RandomWalkState *state) {
    if (random_next(&state->random_state) % 10 < 6) {
        snprintf(state->path, sizeof(state->path), "%s", random_choice(&state->random_state, RANDOM_FREQUENT_PATHS));
        return;
    }
    snprintf(state->path, sizeof(state->path), "%s%s", random_choice(&state->random_state, RANDOM_DIRECTORIES),
             random_choice(&state->random_state, RANDOM_NAMES));
}

// Makes room for a file at state->path: its parents become directories, and whatever is at the path goes away.
static void random_clear_path(RandomWalkState *state) {
    Fixture *fixture = state->fixture;
    String path = string_from_c_string(state->path);
    struct stat status;
    for (uint64_t offset = 1; offset < path.size; offset += 1) {
        if (path.data[offset] != '/') continue;
        const char *parent_path = work_path(fixture, string_slice(path, 0, offset));
        if (lstat(parent_path, &status) == 0 && !S_ISDIR(status.st_mode)) unlink(parent_path);
        mkdir(parent_path, 0755);
    }
    if (lstat(work_path(fixture, path), &status) == 0) test_directory_remove(string_from_c_string(work_path(fixture, path)));
}

static void random_run(RandomWalkState *state, const char *format, ...) __attribute__((format(printf, 2, 3)));

// Runs a shell command in the work tree; it may fail, as git refuses much of what a random script asks for.
static void random_run(RandomWalkState *state, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(state->operation, sizeof(state->operation), format, arguments);
    va_end(arguments);
    test_git_status(&state->fixture->scratch, state->fixture->work_tree_path, "%s", state->operation);
}

static void random_apply_operation(RandomWalkState *state, uint32_t round) {
    Fixture *fixture = state->fixture;
    uint64_t *random_state = &state->random_state;
    random_pick_path(state);
    const char *path = state->path;
    struct stat status;
    bool exists = lstat(work_path(fixture, path), &status) == 0;
    bool is_file = exists && S_ISREG(status.st_mode);
    uint32_t choice = (uint32_t)(random_next(random_state) % 100);
    snprintf(state->operation, sizeof(state->operation), "(operation %u on %s)", choice, path);
    if (choice < 22) {
        random_clear_path(state);
        work_write(fixture, path, random_choice(random_state, RANDOM_CONTENTS));
        if (random_next(random_state) % 2 == 0)
            work_set_times(fixture, path, 5 + (int64_t)(random_next(random_state) % 100));
    } else if (choice < 28) {
        if (!is_file) return;
        String content = {};
        test_file_read(string_from_c_string(work_path(fixture, path)), &fixture->scratch, &content);
        if (random_next(random_state) % 2 == 0) work_write(fixture, string_from_c_string(path), content);
        work_set_times(fixture, path, (int64_t)(random_next(random_state) % 100));
    } else if (choice < 31) {
        if (is_file) chmod(work_path(fixture, path), random_next(random_state) % 2 == 0 ? 0755 : 0644);
    } else if (choice < 38) {
        if (exists) test_directory_remove(string_from_c_string(work_path(fixture, path)));
    } else if (choice < 40) {
        const char *directory = random_choice(random_state, RANDOM_DIRECTORIES);
        if (directory[0] != 0 && lstat(work_path(fixture, directory), &status) == 0) {
            test_directory_remove(string_from_c_string(work_path(fixture, directory)));
        }
    } else if (choice < 52) {
        if (random_next(random_state) % 6 == 0) {
            random_run(state, "git add -A");
        } else {
            random_run(state, "git add -- '%s'", path);
        }
    } else if (choice < 56) {
        random_run(state, "git rm -q -r --cached -- '%s'", path);
    } else if (choice < 59) {
        char source_path[sizeof(state->path)];
        memcpy(source_path, path, sizeof(source_path));
        random_pick_path(state);
        random_run(state, "git mv -k -- '%s' '%s'", source_path, state->path);
    } else if (choice < 66) {
        random_run(state, "git commit -q -m 'round %u'", round);
    } else if (choice < 69) {
        random_run(state, "git branch -f base%u HEAD", (uint32_t)(random_next(random_state) % 3));
    } else if (choice < 72) {
        random_run(state, "git checkout -q %s base%u", random_next(random_state) % 3 == 0 ? "-f" : "",
                   (uint32_t)(random_next(random_state) % 3));
    } else if (choice < 75) {
        random_run(
            state,
            "git checkout -q -b conflict && echo theirs %u > '%s' && git add -- '%s' && git commit -q -m theirs;"
            " git checkout -q - && echo ours %u > '%s' && git add -- '%s' && git commit -q -m ours; git merge -q conflict;"
            " git branch -q -D conflict",
            round, path, path, round, path, path);
    } else if (choice < 77) {
        random_run(state, random_next(random_state) % 2 == 0 ? "git reset -q --hard" : "git merge --abort");
    } else if (choice < 82) {
        const char *directories[] = {".gitignore", "a/.gitignore", "d/.gitignore"};
        const char *ignore_path = directories[random_next(random_state) % 3];
        if (random_next(random_state) % 4 == 0) {
            work_remove(fixture, ignore_path);
            return;
        }
        char content[256];
        snprintf(content, sizeof(content), "%s\n%s\n%s\n", random_choice(random_state, RANDOM_PATTERNS),
                 random_choice(random_state, RANDOM_PATTERNS), random_choice(random_state, RANDOM_PATTERNS));
        snprintf(state->path, sizeof(state->path), "%s", ignore_path);
        random_clear_path(state);
        work_write(fixture, ignore_path, content);
    } else if (choice < 84) {
        const char *directories[] = {"nested", "a/nested", "d/e/nested"};
        random_run(state,
                   "mkdir -p '%s' && cd '%s' && git init -q -b main && echo inside > inside.txt && git add . && git commit "
                   "-q -m nested",
                   directories[choice % 3], directories[choice % 3]);
    } else if (choice < 86) {
        random_run(state, "git -c protocol.file.allow=always submodule --quiet add ../library module%u",
                   (uint32_t)(random_next(random_state) % 2));
    } else if (choice < 88) {
        uint32_t module = (uint32_t)(random_next(random_state) % 2);
        random_run(state, "cd module%u && echo %u >> inside.txt && git commit -q -a -m inner && cd .. %s module%u", module,
                   round, random_next(random_state) % 2 == 0 ? "&& git add" : "&& ls", module);
    } else if (choice < 92) {
        random_clear_path(state);
        const char *target = random_choice(random_state, RANDOM_TARGETS);
        if (strcmp(target, "<root>") == 0) target = (const char *)fixture->root_path.data;
        symlink(target, work_path(fixture, path));
    } else if (choice < 97) {
        const char *flags[] = {"update-index --assume-unchanged",
                               "update-index --no-assume-unchanged",
                               "update-index --skip-worktree",
                               "update-index --no-skip-worktree",
                               "add -N",
                               "update-index --assume-unchanged"};
        random_run(state, "git %s -- '%s'", flags[random_next(random_state) % 6], path);
    } else if (choice < 99) {
        const char *directories[] = {"bulk0/file", "a/bulk1/file", "bulk0/deep/file"};
        const char *stem = directories[random_next(random_state) % 3];
        snprintf(state->path, sizeof(state->path), "%s", stem);
        random_clear_path(state);
        work_write_numbered(fixture, stem, ".txt",
                            GIT_UNTRACKED_DIRECTORY_FILE_LIMIT / 2 - 2 + (uint32_t)(random_next(random_state) % 6));
    } else {
        random_run(state, "rm -rf bulk0 a/bulk1");
    }
}

// Hundreds of work tree states from a script of random operations, each compared with git.
static void test_random_states() {
    uint64_t seeds[64] = {0x5EED0001, 0x5EED0002, 0x5EED0003, 0x5EED0004};
    uint32_t round_count = (uint32_t)test_git_scale(45, 40);
    if (getenv("CX_SOAK") != nullptr) {
        for (uint32_t i = 0; i < 12; i += 1) seeds[i] = 0xABC000 + i + 1000 * (uint64_t)atoi(getenv("CX_SOAK"));
        round_count = 150;
    }
    uint32_t state_count = 0;
    uint64_t kind_counts[5] = {};
    uint64_t directory_count = 0;
    uint64_t hashed_size = 0;
    for (uint64_t seed : seeds) {
        if (seed == 0) continue;
        Fixture fixture = fixture_create();
        test_git_run(
            &fixture.arena, fixture.root_path,
            "git init -q -b main library && cd library && echo one > inside.txt && git add . && git commit -q -m library");
        for (const char *path : RANDOM_FREQUENT_PATHS) work_write(&fixture, path, "one\n");
        git(&fixture, "add . && git commit -q -m first && git branch base0 && git branch base1 && git branch base2");
        RandomWalkState state = {};
        state.fixture = &fixture;
        state.random_state = seed;
        GitChangedFiles changed_files = {};
        bool is_equal = true;
        for (uint32_t round = 0; round < round_count && is_equal; round += 1) {
            arena_rewind(&fixture.scratch, 0);
            uint32_t operation_count = 1 + (uint32_t)(random_next(&state.random_state) % 3);
            for (uint32_t operation_index = 0; operation_index < operation_count && is_equal; operation_index += 1) {
                random_apply_operation(&state, round);
                is_equal = test_directory_links_stay_inside(fixture.root_path);
                CHECK(is_equal);
            }
            if (!is_equal) {
                fprintf(stderr, "  a link leads out of the fixture after: %s\n", state.operation);
                break;
            }
            const char *revision = random_choice(&state.random_state, RANDOM_BASES);
            if (revision != nullptr && test_git_status(&fixture.scratch, fixture.work_tree_path,
                                                       "git rev-parse -q --verify '%s^{commit}'", revision) != 0) {
                revision = "HEAD";
            }
            is_equal = check_against_git(&fixture, revision, &changed_files, "random states", seed, round);
            if (!is_equal) fprintf(stderr, "  last operation: %s\n", state.operation);
            for (uint32_t item_index = 0; item_index < changed_files.count; item_index += 1) {
                kind_counts[(uint32_t)changed_files.items[item_index].kind] += 1;
                directory_count += changed_files.items[item_index].is_directory ? 1 : 0;
            }
            hashed_size += changed_files.hashed_size;
            // What was remembered of earlier states changes nothing.
            if (is_equal && round % 8 == 7) {
                GitChangedFiles fresh_changed_files = {};
                is_equal = check_against_git(&fixture, revision, &fresh_changed_files, "random states, nothing remembered",
                                             seed, round);
                git_changed_files_destroy(&fresh_changed_files);
            }
            state_count += 1;
        }
        git_changed_files_destroy(&changed_files);
        fixture_destroy(&fixture);
    }
    printf("  %u random work tree states compared with git: %llu added, %llu untracked (%llu directories), %llu modified, "
           "%llu removed,"
           " %llu conflicted items; %llu bytes hashed\n",
           state_count, (unsigned long long)kind_counts[(uint32_t)GitChangeKind::Added],
           (unsigned long long)kind_counts[(uint32_t)GitChangeKind::Untracked], (unsigned long long)directory_count,
           (unsigned long long)kind_counts[(uint32_t)GitChangeKind::Modified],
           (unsigned long long)kind_counts[(uint32_t)GitChangeKind::Removed],
           (unsigned long long)kind_counts[(uint32_t)GitChangeKind::Conflicted], (unsigned long long)hashed_size);
    CHECK(kind_counts[0] > 0 && kind_counts[1] > 0 && kind_counts[2] > 0 && kind_counts[3] > 0 && kind_counts[4] > 0);
}

// A repository with `directory_count` directories of `file_count` tracked files each, all with
// the same content and an index that matches them, made without hashing every file through `git add`.
static void fixture_generate_tree(Fixture *fixture, uint32_t directory_count, uint32_t file_count) {
    Arena *arena = &fixture->scratch;
    arena_rewind(arena, 0);
    StringBuilder index_info = string_builder_create((uint64_t)directory_count * file_count * 80 + 64, arena);
    String id = git(fixture, "hash-object -w --stdin <<< content");
    for (uint32_t directory_index = 0; directory_index < directory_count; directory_index += 1) {
        char directory_path[64];
        snprintf(directory_path, sizeof(directory_path), "d%03u", directory_index);
        mkdir(work_path(fixture, directory_path), 0755);
        int32_t directory_descriptor = open(work_path(fixture, directory_path), O_RDONLY | O_DIRECTORY);
        ASSERT(directory_descriptor >= 0);
        for (uint32_t file_index = 0; file_index < file_count; file_index += 1) {
            char name[64];
            snprintf(name, sizeof(name), "f%03u.txt", file_index);
            int32_t descriptor = openat(directory_descriptor, name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            ASSERT(descriptor >= 0 && write(descriptor, "content\n", 8) == 8);
            close(descriptor);
            string_builder_append(&index_info, string_literal("100644 "));
            string_builder_append(&index_info, id);
            string_builder_append(&index_info, string_literal(" 0\t"));
            string_builder_append(&index_info, string_from_c_string(directory_path));
            string_builder_append_byte(&index_info, '/');
            string_builder_append(&index_info, string_from_c_string(name));
            string_builder_append_byte(&index_info, '\n');
        }
        close(directory_descriptor);
    }
    ASSERT(!index_info.is_truncated);
    String info_path = path_join(fixture->root_path, string_literal("index-info"), arena);
    CHECK(test_file_write(info_path, string_builder_string(&index_info)));
    test_git_run(&fixture->arena, fixture->work_tree_path,
                 "git update-index --index-info < ../index-info && git update-index -q --refresh && git commit -q -m tree");
}

// Sets the modification time of every `step`-th file of a generated tree to `seconds_ago`, writing `content` first when it is not null.
static void fixture_touch_tree(Fixture *fixture, uint32_t directory_count, uint32_t file_count, uint32_t step,
                               const char *content, int64_t seconds_ago) {
    struct timeval now = {};
    gettimeofday(&now, nullptr);
    struct timeval times[2] = {{now.tv_sec - seconds_ago, 0}, {now.tv_sec - seconds_ago, 0}};
    uint64_t scratch_mark = fixture->scratch.used_size;
    for (uint32_t file_number = 0; file_number < directory_count * file_count; file_number += step) {
        arena_rewind(&fixture->scratch, scratch_mark);
        char path[64];
        snprintf(path, sizeof(path), "d%03u/f%03u.txt", file_number / file_count, file_number % file_count);
        if (content != nullptr)
            CHECK(test_file_write(string_from_c_string(work_path(fixture, path)), string_from_c_string(content)));
        CHECK(utimes(work_path(fixture, path), times) == 0);
    }
}

struct CancelThread {
    JobControl *control;
    uint64_t delay_nanoseconds;
};

static void *cancel_thread_main(void *argument) {
    CancelThread *thread = (CancelThread *)argument;
    uint64_t end_time = time_now_nanoseconds() + thread->delay_nanoseconds;
    while (time_now_nanoseconds() < end_time) usleep(20);
    thread->control->is_cancel_requested.store(true);
    return nullptr;
}

// Cancellation at random moments: a run ends with the whole list or with Cancelled and an empty one.
static void test_cancellation() {
    Fixture fixture = fixture_create();
    uint32_t directory_count = (uint32_t)test_git_scale(40, 10);
    uint32_t file_count = 100;
    fixture_generate_tree(&fixture, directory_count, file_count);
    fixture_touch_tree(&fixture, directory_count, file_count, 5, nullptr, 50);
    fixture_touch_tree(&fixture, directory_count, file_count, 7, "changed\n", 60);
    work_write_numbered(&fixture, "untracked/file", ".txt", 100);
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    GitChangedFiles reference = {};
    uint64_t start_time = time_now_nanoseconds();
    run_list(&run, &reference);
    uint64_t run_time = time_now_nanoseconds() - start_time;
    uint32_t expected_count = (directory_count * file_count + 6) / 7 + 100;
    CHECK(run.result == GitResult::Ok && reference.count == expected_count);

    JobControl control = {};
    GitChangedFiles changed_files = {};
    CHECK(git_changed_files_list(&run.repository, &run.request, &changed_files, &control) == GitResult::Ok);
    CHECK(control.total_size.load() == 2ull * directory_count * file_count &&
          control.done_size.load() == control.total_size.load());
    CHECK(changed_files.count == reference.count);
    git_changed_files_destroy(&changed_files);
    control.is_cancel_requested.store(true);
    CHECK(git_changed_files_list(&run.repository, &run.request, &changed_files, &control) == GitResult::Cancelled);
    CHECK(changed_files.count == 0 && changed_files.items == nullptr && changed_files.hashed_files.count == 0);

    uint64_t random_state = 0xCA9CE1;
    uint32_t round_count = (uint32_t)test_git_scale(80, 40);
    uint32_t cancelled_count = 0;
    uint64_t delay_limit = run_time + run_time / 4;
    uint64_t rounds_start_time = time_now_nanoseconds();
    for (uint32_t round = 0; round < round_count || cancelled_count == 0 || cancelled_count == round; round += 1) {
        // A machine that became busier or calmer since the run above was timed can make every
        // round end the same way. Then rounds are added, with delays that follow what was seen.
        if (round >= round_count) {
            if ((double)(time_now_nanoseconds() - rounds_start_time) / 1e9 > TEST_PATIENCE_SECONDS) break;
            delay_limit = cancelled_count == 0 ? delay_limit / 2 : delay_limit * 2;
            round_count = round + 1;
        }
        // Every other round starts with nothing remembered, so that files are read while the request arrives.
        if (round % 2 == 0) git_changed_files_destroy(&changed_files);
        control.is_cancel_requested.store(false);
        CancelThread thread = {&control, random_next(&random_state) % (delay_limit + 1)};
        pthread_t thread_handle;
        CHECK(pthread_create(&thread_handle, nullptr, cancel_thread_main, &thread) == 0);
        GitResult result = git_changed_files_list(&run.repository, &run.request, &changed_files, &control);
        pthread_join(thread_handle, nullptr);
        bool is_valid = false;
        if (result == GitResult::Cancelled) {
            cancelled_count += 1;
            is_valid = changed_files.count == 0 && changed_files.items == nullptr && !changed_files.is_truncated;
        } else if (result == GitResult::Ok) {
            is_valid = changed_files.count == reference.count;
            for (uint32_t item_index = 0; is_valid && item_index < reference.count; item_index += 1) {
                is_valid = string_equals(changed_files.items[item_index].path, reference.items[item_index].path) &&
                           changed_files.items[item_index].kind == reference.items[item_index].kind;
            }
        }
        CHECK(is_valid);
        if (!is_valid) fprintf(stderr, "  cancellation: seed 0xCA9CE1 round %u result %d\n", round, (int)result);
        CHECK(run.repository.scratch.used_size == 0);
    }
    // What cancelled runs remembered is true: a full run with it gives the list.
    run_list(&run, &changed_files);
    CHECK(run.result == GitResult::Ok && changed_files.count == reference.count);
    printf("  %u of %u runs cancelled; a full run takes %.1f ms\n", cancelled_count, round_count, (double)run_time / 1e6);
    CHECK(cancelled_count > 0 && cancelled_count < round_count);
    run_close(&run);
    git_changed_files_destroy(&changed_files);
    git_changed_files_destroy(&reference);
    fixture_destroy(&fixture);
}

// GIT_CHANGED_FILE_LIMIT and a full arena: the list stops and says so.
static void test_truncation() {
    Fixture fixture = fixture_create();
    work_write(&fixture, "a.txt", "one\n");
    git(&fixture, "add . && git commit -q -m first");
    Arena arena = arena_create(1ull << 30);
    uint32_t base_file_count = GIT_CHANGED_FILE_LIMIT + 1000;
    GitTreeFile *base_files = arena_allocate_array<GitTreeFile>(&arena, base_file_count);
    uint8_t *paths = arena_allocate(&arena, (uint64_t)base_file_count * 16, 1);
    ASSERT(base_files != nullptr && paths != nullptr);
    for (uint32_t file_index = 0; file_index < base_file_count; file_index += 1) {
        snprintf((char *)paths + (uint64_t)file_index * 16, 16, "gone/t/%07u", file_index);
        base_files[file_index].path = String{paths + (uint64_t)file_index * 16, 14};
        base_files[file_index].mode = GIT_MODE_FILE;
    }
    GitChangedFiles changed_files = {};
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, nullptr, &run);
    run.request.base_files = base_files;
    run.request.base_file_count = base_file_count;
    run.base_files = base_files;
    run.base_file_count = base_file_count;
    uint64_t start_time = time_now_nanoseconds();
    run_list(&run, &changed_files);
    uint64_t elapsed_time = time_now_nanoseconds() - start_time;
    CHECK(run.result == GitResult::Ok && changed_files.is_truncated && changed_files.count == GIT_CHANGED_FILE_LIMIT);
    bool is_prefix =
        changed_files.count == GIT_CHANGED_FILE_LIMIT && string_equals(changed_files.items[0].path, string_literal("a.txt"));
    for (uint32_t item_index = 1; is_prefix && item_index < changed_files.count; item_index += 1) {
        is_prefix = string_equals(changed_files.items[item_index].path, base_files[item_index - 1].path) &&
                    changed_files.items[item_index].kind == GitChangeKind::Removed &&
                    changed_files.items[item_index].base_file_index == item_index - 1;
    }
    CHECK(is_prefix);
    printf("  %u removed files of a generated base, cut at GIT_CHANGED_FILE_LIMIT: %.1f ms\n", base_file_count,
           (double)elapsed_time / 1e6);
    // One item below the limit is not truncated.
    run.request.base_file_count = GIT_CHANGED_FILE_LIMIT - 1;
    run_list(&run, &changed_files);
    CHECK(run.result == GitResult::Ok && !changed_files.is_truncated && changed_files.count == GIT_CHANGED_FILE_LIMIT);

    // Names of growing size, all slices of one run of bytes: their paths fill the arena first.
    uint32_t long_name_count = 60000;
    uint64_t first_name_size = 2000;
    arena_rewind(&arena, 0);
    base_files = arena_allocate_array<GitTreeFile>(&arena, long_name_count);
    uint8_t *run_of_bytes = arena_allocate(&arena, first_name_size + long_name_count, 1);
    ASSERT(base_files != nullptr && run_of_bytes != nullptr);
    memset(run_of_bytes, 'n', first_name_size + long_name_count);
    for (uint32_t file_index = 0; file_index < long_name_count; file_index += 1) {
        base_files[file_index].path = String{run_of_bytes, first_name_size + file_index};
        base_files[file_index].mode = GIT_MODE_FILE;
    }
    run.request.base_files = base_files;
    run.request.base_file_count = long_name_count;
    run.base_files = base_files;
    run.base_file_count = long_name_count;
    run_list(&run, &changed_files);
    CHECK(run.result == GitResult::Ok && changed_files.is_truncated);
    CHECK(changed_files.count > 30000 && changed_files.count < long_name_count);
    CHECK(changed_files.arena.used_size <= GIT_CHANGED_FILES_ARENA_SIZE);
    changed_files_check_invariants(&changed_files, &run);
    printf("  paths that fill the arena: %u of %u items listed\n", changed_files.count, long_name_count);
    run_close(&run);
    git_changed_files_destroy(&changed_files);
    arena_destroy(&arena);
    fixture_destroy(&fixture);
}

struct MoveThread {
    const char *path;
    const char *moved_path;
    std::atomic<bool> should_stop;
    uint32_t move_count;
};

static void *move_thread_main(void *argument) {
    MoveThread *thread = (MoveThread *)argument;
    while (!thread->should_stop.load()) {
        if (rename(thread->path, thread->moved_path) == 0) {
            thread->move_count += 1;
            usleep(300);
            rename(thread->moved_path, thread->path);
        }
        usleep(700);
    }
    return nullptr;
}

// A directory that goes away and comes back while runs are under way: the work tree itself, and
// a directory of tracked files. A run fails or lists what it saw; it never lists a path twice
// or out of order. While the work tree is moved a run stays in the directory it opened, so its
// files never look removed.
static void test_work_tree_disappears() {
    Fixture fixture = fixture_create();
    uint32_t directory_count = 6;
    fixture_generate_tree(&fixture, directory_count, 100);
    work_write_numbered(&fixture, "d000/untracked", ".txt", 20);
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    GitChangedFiles reference = {};
    run_list(&run, &reference);
    CHECK(run.result == GitResult::Ok && reference.count == 20);

    const char *moved_names[] = {"work", "work/d000", "work/d003"};
    GitChangedFiles changed_files = {};
    for (const char *moved_name : moved_names) {
        MoveThread thread = {};
        thread.path = (const char *)path_join(fixture.root_path, string_from_c_string(moved_name), &fixture.arena).data;
        thread.moved_path = (const char *)path_join(fixture.root_path, string_literal("moved-away"), &fixture.arena).data;
        pthread_t thread_handle;
        CHECK(pthread_create(&thread_handle, nullptr, move_thread_main, &thread) == 0);
        uint32_t result_counts[3] = {};
        uint32_t round_count = 100;
        for (uint32_t round = 0; round < round_count; round += 1) {
            GitResult result = git_changed_files_list(&run.repository, &run.request, &changed_files, nullptr);
            CHECK(result == GitResult::Ok || result == GitResult::SystemError);
            if (result == GitResult::Ok) {
                changed_files_check_invariants(&changed_files, &run);
                result_counts[changed_files.count == reference.count ? 0 : 1] += 1;
            } else {
                CHECK(changed_files.count == 0 && changed_files.items == nullptr);
                result_counts[2] += 1;
                usleep(500);
            }
            CHECK(run.repository.scratch.used_size == 0);
        }
        thread.should_stop.store(true);
        pthread_join(thread_handle, nullptr);
        printf("  %s moved away and back %u times during %u runs: %u lists as before, %u other lists, %u failed runs\n",
               moved_name, thread.move_count, round_count, result_counts[0], result_counts[1], result_counts[2]);
        if (moved_name == moved_names[0]) CHECK(result_counts[1] == 0);
        run_list(&run, &changed_files);
        CHECK(run.result == GitResult::Ok && changed_files.count == reference.count);
    }
    run_close(&run);
    git_changed_files_destroy(&changed_files);
    git_changed_files_destroy(&reference);
    fixture_destroy(&fixture);
}

struct Measurement {
    double milliseconds;
    double thread_milliseconds;   // processor time of the calling thread: what the bounds judge
    uint64_t system_call_count;
    uint64_t hashed_size;
    uint32_t count;
    GitResult result;
};

static Measurement run_measure(Run *run, GitChangedFiles *changed_files, const char *label) {
    uint64_t system_call_count = git_system_call_count.load();
    TestTimes start_times = test_times_now();
    run_list(run, changed_files);
    TestTimes times = test_times_since(start_times);
    Measurement measurement = {};
    measurement.milliseconds = (double)times.clock_nanoseconds / 1e6;
    measurement.thread_milliseconds = (double)times.thread_nanoseconds / 1e6;
    measurement.system_call_count = git_system_call_count.load() - system_call_count;
    measurement.hashed_size = changed_files->hashed_size;
    measurement.count = changed_files->count;
    measurement.result = run->result;
    printf("  %-58s %9.1f ms %8llu system calls %9llu bytes read %7u changed files\n", label, measurement.milliseconds,
           (unsigned long long)measurement.system_call_count, (unsigned long long)measurement.hashed_size,
           measurement.count);
    return measurement;
}

// The costs the header states, measured: printed for the report, checked only against gross bounds.
// A full run of 100 thousand files spends most of a minute making them, so it is asked for with
// CX_MEASURE_FULL=1; otherwise the tree is a tenth of that.
static void test_measurements() {
    uint32_t directory_count = (uint32_t)test_git_scale(25, 5);
    if (getenv("CX_MEASURE_FULL") != nullptr) directory_count = 250;
    uint32_t file_count = 400;
    uint32_t tracked_count = directory_count * file_count;
    Fixture fixture = fixture_create();
    uint64_t start_time = time_now_nanoseconds();
    fixture_generate_tree(&fixture, directory_count, file_count);
    printf("  %u tracked files in %u directories (made in %.0f ms)\n", tracked_count, directory_count,
           (double)(time_now_nanoseconds() - start_time) / 1e6);
    arena_rewind(&fixture.scratch, 0);
    Run run = {};
    run_open(&fixture, "HEAD", &run);
    GitChangedFiles changed_files = {};

    Measurement unchanged = run_measure(&run, &changed_files, "nothing changed, index stat() values match");
    CHECK(unchanged.result == GitResult::Ok && unchanged.count == 0 && unchanged.hashed_size == 0);
    Measurement unchanged_again = run_measure(&run, &changed_files, "the same again");
    printf("  system calls per tracked file: %.3f\n", (double)unchanged_again.system_call_count / tracked_count);
    CHECK(unchanged_again.system_call_count <= 2ull * tracked_count + 4ull * directory_count + 64);
    double bound_milliseconds = 50 * unchanged.thread_milliseconds + 1000;
    start_time = time_now_nanoseconds();
    git(&fixture, "status --porcelain | wc -l");
    printf("  for comparison, `git status --porcelain` (a process, its index refresh included): %.1f ms\n",
           (double)(time_now_nanoseconds() - start_time) / 1e6);

    // Every file touched and none changed: nothing the index says proves a file unchanged.
    fixture_touch_tree(&fixture, directory_count, file_count, 1, nullptr, 100);
    Measurement cold = run_measure(&run, &changed_files, "all touched, none changed, no hashed files (cold)");
    CHECK(cold.result == GitResult::Ok && cold.count == 0 && cold.hashed_size == 8ull * tracked_count);
    CHECK(changed_files.hashed_files.count == tracked_count);
    Measurement warm = run_measure(&run, &changed_files, "all touched, none changed, hashed files kept (warm)");
    CHECK(warm.result == GitResult::Ok && warm.count == 0 && warm.hashed_size == 0);
    CHECK(warm.thread_milliseconds < bound_milliseconds);
    printf("  system calls per tracked file: cold %.3f, warm %.3f\n", (double)cold.system_call_count / tracked_count,
           (double)warm.system_call_count / tracked_count);

    // 1000 files modified in an index that matches all the others.
    test_git_run(&fixture.arena, fixture.work_tree_path, "git update-index -q --refresh");
    uint32_t step = tracked_count / 1000;
    uint32_t modified_count = (tracked_count + step - 1) / step;
    fixture_touch_tree(&fixture, directory_count, file_count, step, "modified\n", 50);
    GitChangedFiles fresh_changed_files = {};
    Measurement modified_cold = run_measure(&run, &fresh_changed_files, "1000 modified files, no hashed files (cold)");
    CHECK(modified_cold.result == GitResult::Ok && modified_cold.count == modified_count &&
          modified_cold.hashed_size == 9ull * modified_count);
    Measurement modified_warm = run_measure(&run, &fresh_changed_files, "1000 modified files, hashed files kept (warm)");
    CHECK(modified_warm.result == GitResult::Ok && modified_warm.count == modified_count && modified_warm.hashed_size == 0);
    CHECK(modified_warm.thread_milliseconds < bound_milliseconds);
    bool is_as_git_says = check_against_git(&fixture, "HEAD", &fresh_changed_files, "1000 modified files", 0, 0);
    CHECK(is_as_git_says);
    git_changed_files_destroy(&fresh_changed_files);

    // The same files untracked: no index and no base.
    work_remove(&fixture, ".git/index");
    run.request.base_file_count = 0;
    run.base_file_count = 0;
    Measurement untracked = run_measure(&run, &changed_files, "all untracked, in directories of 400 files");
    CHECK(untracked.result == GitResult::Ok && untracked.count == directory_count && untracked.hashed_size == 0);
    CHECK(untracked.thread_milliseconds < bound_milliseconds);
    work_write(&fixture, ".git/info/exclude", "*.txt\n");
    Measurement ignored_files = run_measure(&run, &changed_files, "the same, every file ignored by its name");
    CHECK(ignored_files.result == GitResult::Ok && ignored_files.count == 0);
    CHECK(ignored_files.thread_milliseconds < bound_milliseconds);
    work_write(&fixture, ".git/info/exclude", "/d*/\n");
    Measurement ignored_directories = run_measure(&run, &changed_files, "the same, every directory ignored");
    CHECK(ignored_directories.result == GitResult::Ok && ignored_directories.count == 0);

    // One untracked directory that holds them all, and one flat directory of a tenth as many files.
    test_git_run(&fixture.arena, fixture.work_tree_path, "mkdir untracked && mv d[0-9]* untracked/");
    work_write(&fixture, ".git/info/exclude", "");
    Measurement untracked_directory = run_measure(&run, &changed_files, "one untracked directory of all files, not ignored");
    CHECK(untracked_directory.result == GitResult::Ok && untracked_directory.count == 1);
    if (untracked_directory.count == 1) {
        CHECK(string_equals(changed_files.items[0].path, string_literal("untracked/")) &&
              changed_files.items[0].is_directory);
    }
    CHECK(untracked_directory.thread_milliseconds < bound_milliseconds);
    work_write(&fixture, ".git/info/exclude", "/untracked/\n");
    Measurement ignored_directory = run_measure(&run, &changed_files, "one untracked directory of all files, ignored");
    CHECK(ignored_directory.result == GitResult::Ok && ignored_directory.count == 0);
    CHECK(ignored_directory.thread_milliseconds < bound_milliseconds);
    uint32_t flat_count = getenv("CX_MEASURE_FULL") != nullptr ? tracked_count : tracked_count / 10;
    work_write_numbered(&fixture, "flat/file", ".txt", flat_count);
    char label[128];
    snprintf(label, sizeof(label), "one untracked directory with %u entries, not ignored", flat_count);
    Measurement flat = run_measure(&run, &changed_files, label);
    CHECK(flat.result == GitResult::Ok && flat.count == (flat_count > GIT_UNTRACKED_DIRECTORY_FILE_LIMIT ? 1 : flat_count));
    CHECK(flat.thread_milliseconds < bound_milliseconds);
    work_write(&fixture, ".git/info/exclude", "/untracked/\n/flat/\n");
    snprintf(label, sizeof(label), "one untracked directory with %u entries, ignored", flat_count);
    Measurement ignored_flat = run_measure(&run, &changed_files, label);
    CHECK(ignored_flat.result == GitResult::Ok && ignored_flat.count == 0);
    CHECK(ignored_flat.thread_milliseconds < bound_milliseconds);
    run_close(&run);
    git_changed_files_destroy(&changed_files);
    fixture_destroy(&fixture);
}

int32_t main() {
    if (getenv("CX_SOAK") != nullptr) {
        test_random_states();
        return test_finish("git_changed_files");
    }
    test_git_end_test("");
    test_tracked_files();
    test_git_end_test("test_tracked_files");
    test_untracked_files();
    test_git_end_test("test_untracked_files");
    test_untracked_directories();
    test_git_end_test("test_untracked_directories");
    test_hashing_and_racy_margin();
    test_git_end_test("test_hashing_and_racy_margin");
    test_index_racy_entries();
    test_git_end_test("test_index_racy_entries");
    test_index_entry_of_size_zero();
    test_git_end_test("test_index_entry_of_size_zero");
    test_line_terminators();
    test_git_end_test("test_line_terminators");
    test_large_file();
    test_git_end_test("test_large_file");
    test_hash_limits();
    test_git_end_test("test_hash_limits");
    test_hashed_file_limit();
    test_git_end_test("test_hashed_file_limit");
    test_index_flags();
    test_git_end_test("test_index_flags");
    test_sparse_index();
    test_git_end_test("test_sparse_index");
    test_base_and_index_differ();
    test_git_end_test("test_base_and_index_differ");
    test_bases();
    test_git_end_test("test_bases");
    test_conflicts();
    test_git_end_test("test_conflicts");
    test_submodules_and_nested_repositories();
    test_git_end_test("test_submodules_and_nested_repositories");
    test_symbolic_links();
    test_git_end_test("test_symbolic_links");
    test_kind_changes();
    test_git_end_test("test_kind_changes");
    test_decomposed_names();
    test_git_end_test("test_decomposed_names");
    test_case_insensitive_rename();
    test_git_end_test("test_case_insensitive_rename");
    test_directory_path();
    test_git_end_test("test_directory_path");
    test_unusual_names();
    test_git_end_test("test_unusual_names");
    test_index_lock_and_failures();
    test_git_end_test("test_index_lock_and_failures");
    test_unreadable();
    test_git_end_test("test_unreadable");
    test_hostile_base();
    test_git_end_test("test_hostile_base");
    test_deep_directories();
    test_git_end_test("test_deep_directories");
    if (getenv("CX_SKIP_RANDOM") == nullptr) test_random_states();
    test_git_end_test("test_random_states");
    test_cancellation();
    test_git_end_test("test_cancellation");
    test_truncation();
    test_git_end_test("test_truncation");
    test_work_tree_disappears();
    test_git_end_test("test_work_tree_disappears");
    test_measurements();
    test_git_end_test("test_measurements");
    return test_finish("git_changed_files");
}
