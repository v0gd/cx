#include "test_git_changed_files_states.h"

#include <pthread.h>

#include "git/git_file.h"

// readdir() answers an error like the end of a listing. A listing that broke off must not pass for
// a whole one: the packs, refs and files it lacks would be taken for gone.
static void test_directory_listing_that_breaks_off() {
    Arena arena = arena_create(1 << 20);
    String directory_path = test_directory_create(&arena);
    constexpr uint32_t FILE_COUNT = 3000;
    for (uint32_t file_index = 0; file_index < FILE_COUNT; file_index += 1) {
        char name[64];
        snprintf(name, sizeof(name), "a-file-with-a-long-name-%u", file_index);
        CHECK(test_file_write(test_git_path(&arena, directory_path, name), String{}));
    }
    GitPathBuffer path;
    git_path_buffer_set(&path, directory_path);
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        GitDirectory directory = {};
        CHECK(git_directory_open(&directory, &path) == GitResult::Ok);
        GitDirectoryEntry entry = {};
        bool has_entry = false;
        GitResult result = git_directory_read_next(&directory, &entry, &has_entry);
        CHECK(result == GitResult::Ok && has_entry);
        // The second pass takes the descriptor away under the listing, which holds only a part of the
        // names by then: the next read of the directory fails.
        if (pass == 1) CHECK(close(dirfd((DIR *)directory.handle)) == 0);
        uint32_t entry_count = 1;
        while (result == GitResult::Ok && has_entry) {
            result = git_directory_read_next(&directory, &entry, &has_entry);
            if (result == GitResult::Ok && has_entry) entry_count += 1;
        }
        if (pass == 0) CHECK(result == GitResult::Ok && entry_count == FILE_COUNT);
        if (pass == 1) CHECK(result == GitResult::SystemError && !has_entry && entry_count < FILE_COUNT);
        git_directory_close(&directory);
    }
    test_directory_remove(directory_path);
    arena_destroy(&arena);
}

struct TargetRun {
    GitRepository repository;
    GitChangedFilesRequest request;
    GitResult result;
};

// Opens the repository of the fixture for runs against its first commit, without limits on reading.
static void target_open(StatesFixture *fixture, TargetRun *run) {
    *run = {};
    CHECK(git_repository_open(&run->repository, fixture->work_tree_path) == GitResult::Ok);
    GitObjectId commit_id = test_git_id(string_from_c_string(fixture->commit_ids[0]), run->repository.object_id_size);
    GitCommit commit = {};
    GitTreeFile *base_files = nullptr;
    CHECK(git_commit_read(&run->repository, commit_id, &fixture->arena, &commit) == GitResult::Ok);
    CHECK(git_tree_list_files(&run->repository, commit.tree_id, &fixture->arena, &base_files, &run->request.base_file_count,
                              nullptr) == GitResult::Ok);
    run->request.base_files = base_files;
    run->request.hashed_file_size_limit = UINT64_MAX;
    run->request.hashed_size_limit = UINT64_MAX;
}

// The list as lines "<letter> <path>": A, U (untracked), D (untracked directory), M, V (modified
// and unverified), R (removed), C (conflicted); a run that failed as its result alone.
static String target_lines(StatesFixture *fixture, GitResult result, const GitChangedFiles *changed_files) {
    StringBuilder lines = string_builder_create(1 << 16, &fixture->step_arena);
    if (result != GitResult::Ok) {
        string_builder_append(&lines, string_literal("result "));
        string_builder_append_uint64(&lines, (uint64_t)result);
        string_builder_append_byte(&lines, '\n');
    }
    for (uint32_t index = 0; index < changed_files->count; index += 1) {
        const GitChangedFile *item = &changed_files->items[index];
        uint8_t letter = (uint8_t)"AUMRC"[(uint32_t)item->kind];
        if (item->is_directory) letter = 'D';
        if (item->is_unverified) letter = 'V';
        string_builder_append_byte(&lines, letter);
        string_builder_append_byte(&lines, ' ');
        string_builder_append(&lines, item->path);
        string_builder_append_byte(&lines, '\n');
    }
    return string_builder_string(&lines);
}

static void target_check(StatesFixture *fixture, TargetRun *run, GitChangedFiles *changed_files, const char *expected_lines,
                         int32_t line) {
    run->result = git_changed_files_list(&run->repository, &run->request, changed_files, nullptr);
    String lines = target_lines(fixture, run->result, changed_files);
    test_check_count += 1;
    if (string_equals(lines, string_from_c_string(expected_lines))) return;
    test_report_failure("the list is the expected one", __FILE__, line);
    printf("  expected:\n%s  listed:\n%s", expected_lines, states_escape(fixture, lines));
}

#define CHECK_RUN(fixture, run, changed_files, expected_lines)                                                              \
    target_check(fixture, run, changed_files, expected_lines, __LINE__)

static void target_set_modification_time(StatesFixture *fixture, const char *path, int64_t seconds, int64_t nanoseconds) {
    struct timespec times[2] = {{seconds, nanoseconds}, {seconds, nanoseconds}};
    CHECK(utimensat(AT_FDCWD, states_absolute_path(fixture, path), times, AT_SYMLINK_NOFOLLOW) == 0);
}

static void target_write_uint32(uint8_t *bytes, uint64_t value) {
    for (uint32_t index = 0; index < 4; index += 1) bytes[index] = (uint8_t)(value >> (24 - 8 * index));
}

// Gives the entry of "a", the first of the fixture's index, the times of `status`, with or without
// their nanoseconds, and leaves its size as it is.
static void target_index_set_first_entry_times(StatesFixture *fixture, const struct stat *status, bool has_nanoseconds) {
    constexpr uint64_t ENTRY_OFFSET = 12;
    String content = {};
    test_file_read(string_from_c_string(states_absolute_path(fixture, ".git/index")), &fixture->arena, &content);
    CHECK(content.size > ENTRY_OFFSET + 64 + CC_SHA1_DIGEST_LENGTH && content.data[ENTRY_OFFSET + 62] == 'a' &&
          content.data[ENTRY_OFFSET + 63] == 0);
    uint8_t *bytes = arena_allocate(&fixture->arena, content.size, 1);
    ASSERT(bytes != nullptr);
    memcpy(bytes, content.data, content.size);
    target_write_uint32(bytes + ENTRY_OFFSET + 0, (uint64_t)status->st_ctimespec.tv_sec);
    target_write_uint32(bytes + ENTRY_OFFSET + 4, has_nanoseconds ? (uint64_t)status->st_ctimespec.tv_nsec : 0);
    target_write_uint32(bytes + ENTRY_OFFSET + 8, (uint64_t)status->st_mtimespec.tv_sec);
    target_write_uint32(bytes + ENTRY_OFFSET + 12, has_nanoseconds ? (uint64_t)status->st_mtimespec.tv_nsec : 0);
    CC_SHA1(bytes, (CC_LONG)(content.size - CC_SHA1_DIGEST_LENGTH), bytes + content.size - CC_SHA1_DIGEST_LENGTH);
    CHECK(test_file_write(string_from_c_string(states_absolute_path(fixture, ".git/index")), String{bytes, content.size}));
}

// Rule 2 with an index that holds times in whole seconds, as a git built without nanoseconds and
// other programs write it. The entry of "a" gets the stat() values of the file "a" without their
// nanoseconds, while the file holds other bytes of the same size: the state after a writer that
// changed the file between git's lstat() and the moment the index was written.
static void test_index_times_in_whole_seconds() {
    StatesFixture fixture = {};
    states_fixture_create(&fixture, 1);
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "a")), string_literal("two\n")));
    struct stat status;
    CHECK(lstat(states_absolute_path(&fixture, "a"), &status) == 0);
    int64_t seconds = (int64_t)status.st_mtimespec.tv_sec - 100;
    target_set_modification_time(&fixture, "a", seconds, 400000000);
    CHECK(lstat(states_absolute_path(&fixture, "a"), &status) == 0);

    target_index_set_first_entry_times(&fixture, &status, false);

    TargetRun run = {};
    target_open(&fixture, &run);
    struct Case {
        int64_t index_seconds;
        int64_t index_nanoseconds;
        const char *expected_lines;
        const char *git_lines;
    };
    // The index written later in the second of the file's modification: the times cannot tell
    // whether the file changed before or after git looked, so the file is read. One second on they
    // are taken to tell, as git takes them.
    const Case cases[] = {
        {seconds, 800000000, "M a\n", "a\n"},
        {seconds, 400000000, "M a\n", "a\n"},
        {seconds + 1, 0, "", ""},
        {seconds + 1, 100000000, "", ""},
    };
    for (const Case &test_case : cases) {
        target_set_modification_time(&fixture, ".git/index", test_case.index_seconds, test_case.index_nanoseconds);
        GitChangedFiles changed_files = {};
        CHECK_RUN(&fixture, &run, &changed_files, test_case.expected_lines);
        git_changed_files_destroy(&changed_files);
        // git answers from a copy of the index that has the time of the index, and leaves the index alone.
        String git_lines =
            test_git_run(&fixture.step_arena, fixture.work_tree_path,
                         "cp -p .git/index ../index-copy && GIT_INDEX_FILE=../index-copy git diff-files --name-only");
        if (git_lines.size > 0) git_lines.size += 1;
        CHECK(string_equals(git_lines, string_from_c_string(test_case.git_lines)));
    }
    git_repository_close(&run.repository);
    states_fixture_destroy(&fixture);
}

// Sizes that are equal modulo 2^32, files that share stat() values or a path_hash, and an index
// that is replaced between runs: what rule 2 and the hashed files may and may not take for unchanged.
static void test_sizes_hard_links_and_hashed_files() {
    StatesFixture fixture = {};
    states_fixture_create(&fixture, 1);
    TargetRun run = {};
    target_open(&fixture, &run);
    GitChangedFiles changed_files = {};
    CHECK_RUN(&fixture, &run, &changed_files, "");

    // "a" grows by 4 GB of nothing. With the times of the file, its index entry, which holds the
    // size modulo 2^32, says that the file is unchanged, to git as well.
    constexpr uint64_t LARGE_SIZE = (1ull << 32) + 4;
    CHECK(truncate(states_absolute_path(&fixture, "a"), (off_t)LARGE_SIZE) == 0);
    struct stat status;
    CHECK(lstat(states_absolute_path(&fixture, "a"), &status) == 0);
    target_set_modification_time(&fixture, "a", (int64_t)status.st_mtimespec.tv_sec - 100, 123456789);
    CHECK(lstat(states_absolute_path(&fixture, "a"), &status) == 0 && (uint64_t)status.st_size == LARGE_SIZE);
    String index_content = {};
    test_file_read(string_from_c_string(states_absolute_path(&fixture, ".git/index")), &fixture.arena, &index_content);
    target_index_set_first_entry_times(&fixture, &status, true);
    CHECK_RUN(&fixture, &run, &changed_files, "");
    CHECK(changed_files.hashed_size == 0 && changed_files.hashed_files.count == 0);
    String git_lines =
        test_git_run(&fixture.step_arena, fixture.work_tree_path,
                     "cp -p .git/index ../index-copy && GIT_INDEX_FILE=../index-copy git diff-files --name-only");
    CHECK(git_lines.size == 0);
    // A hashed file is its whole size: one remembered with 4 bytes and these times is another file.
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, ".git/index")), index_content));
    GitHashedFile small = {};
    small.path_hash = hash_bytes((const uint8_t *)"a", 1);
    small.size = 4;
    small.inode = (uint64_t)status.st_ino;
    small.modified_nanoseconds = (int64_t)status.st_mtimespec.tv_sec * 1000000000 + status.st_mtimespec.tv_nsec;
    small.changed_nanoseconds = (int64_t)status.st_ctimespec.tv_sec * 1000000000 + status.st_ctimespec.tv_nsec;
    small.id = run.request.base_files[0].id;
    CHECK(string_equals(run.request.base_files[0].path, string_literal("a")));
    *array_append(&changed_files.hashed_files) = small;
    CHECK(hash_index_insert(&changed_files.hashed_file_index, small.path_hash, 0));
    run.request.hashed_file_size_limit = 1 << 20;
    CHECK_RUN(&fixture, &run, &changed_files, "V a\n");
    CHECK(changed_files.hashed_size == 0);
    // With its size alone right, the entry is still that of this file.
    changed_files.hashed_files.items[0].size = LARGE_SIZE;
    CHECK_RUN(&fixture, &run, &changed_files, "");
    CHECK(changed_files.hashed_size == 0);
    run.request.hashed_file_size_limit = UINT64_MAX;
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "a")), string_literal("one\n")));
    target_set_modification_time(&fixture, "a", (int64_t)status.st_mtimespec.tv_sec, 0);

    // An entry under the path_hash of d/b.txt with the stat() values of another file, as two paths
    // with one hash leave it: d/b.txt is read, and the entry is its own afterwards.
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "d/b.txt")), string_literal("TWO\nlines\n")));
    target_set_modification_time(&fixture, "d/b.txt", (int64_t)status.st_mtimespec.tv_sec, 0);
    CHECK_RUN(&fixture, &run, &changed_files, "M d/b.txt\n");
    uint32_t hashed_file_index = INVALID_INDEX;
    for (uint32_t index = 0; index < changed_files.hashed_files.count; index += 1) {
        if (changed_files.hashed_files.items[index].path_hash == hash_bytes((const uint8_t *)"d/b.txt", 7)) {
            hashed_file_index = index;
        }
    }
    CHECK(hashed_file_index != INVALID_INDEX);
    if (hashed_file_index != INVALID_INDEX) {
        uint64_t hashed_file_count = changed_files.hashed_files.count;
        GitHashedFile *hashed = &changed_files.hashed_files.items[hashed_file_index];
        GitHashedFile own = *hashed;
        hashed->inode += 1;
        hashed->id = run.request.base_files[1].id;
        CHECK_RUN(&fixture, &run, &changed_files, "M d/b.txt\n");
        CHECK(changed_files.hashed_size == 10 && changed_files.hashed_files.count == hashed_file_count);
        CHECK(memcmp(&changed_files.hashed_files.items[hashed_file_index], &own, sizeof(own)) == 0);
        CHECK_RUN(&fixture, &run, &changed_files, "M d/b.txt\n");
        CHECK(changed_files.hashed_size == 0);
    }

    // The index replaced by one that holds the new content: nothing is read again, and the list
    // says which index it belongs to.
    uint64_t index_fingerprint = changed_files.index_fingerprint;
    test_git_run(&fixture.step_arena, fixture.work_tree_path, "git add d/b.txt");
    CHECK_RUN(&fixture, &run, &changed_files, "M d/b.txt\n");
    CHECK(changed_files.hashed_size == 0 && changed_files.index_fingerprint != index_fingerprint);
    CHECK(changed_files.index_fingerprint == git_index_fingerprint(&run.repository));
    test_git_run(&fixture.step_arena, fixture.work_tree_path, "git reset -q");
    CHECK_RUN(&fixture, &run, &changed_files, "M d/b.txt\n");
    CHECK(changed_files.index_fingerprint == git_index_fingerprint(&run.repository));

    // Hard links: two tracked paths of one file change together, and of the links of a tracked file
    // the one whose name differs from the tracked name in case alone is the tracked path (rule 9).
    CHECK(link(states_absolute_path(&fixture, "d/b.txt"), states_absolute_path(&fixture, "d/linked.txt")) == 0);
    test_git_run(&fixture.step_arena, fixture.work_tree_path, "git add d/linked.txt");
    CHECK_RUN(&fixture, &run, &changed_files, "M d/b.txt\nA d/linked.txt\n");
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "d/linked.txt")),
                          string_literal("two\nlines\n")));
    CHECK_RUN(&fixture, &run, &changed_files, "A d/linked.txt\n");
    if (run.repository.is_case_insensitive) {
        CHECK(rename(states_absolute_path(&fixture, "d/s/K"), states_absolute_path(&fixture, "d/s/k")) == 0);
        CHECK(link(states_absolute_path(&fixture, "d/s/k"), states_absolute_path(&fixture, "d/s/a-link")) == 0);
        CHECK(link(states_absolute_path(&fixture, "d/s/k"), states_absolute_path(&fixture, "d/s/z-link")) == 0);
        CHECK_RUN(&fixture, &run, &changed_files, "A d/linked.txt\nU d/s/a-link\nU d/s/z-link\n");
    }
    git_changed_files_destroy(&changed_files);
    git_repository_close(&run.repository);
    states_fixture_destroy(&fixture);
}

// Rule 9 where the index, the base and the disk spell one directory in several ways.
static void test_directory_spelled_in_two_ways() {
    StatesFixture fixture = {};
    states_fixture_create(&fixture, 1);
    TargetRun run = {};
    target_open(&fixture, &run);
    if (!run.repository.is_case_insensitive) {
        printf("  (the file system tells names apart by case: not tested)\n");
        git_repository_close(&run.repository);
        states_fixture_destroy(&fixture);
        return;
    }
    // The index holds d/b.txt and d/s/K from the commit and D/x.txt, D/S/y.txt besides; one
    // directory d is on disk. Every file of it is a tracked one; u.txt in two places is not.
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "d/x.txt")), string_literal("x\n")));
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "d/s/y.txt")), string_literal("y\n")));
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "d/u.txt")), string_literal("u\n")));
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "d/s/u.txt")), string_literal("u\n")));
    test_git_run(&fixture.step_arena, fixture.work_tree_path,
                 "git update-index --add --cacheinfo 100644,$(git hash-object -w d/x.txt),D/x.txt "
                 "--cacheinfo 100644,$(git hash-object -w d/s/y.txt),D/S/y.txt");
    GitChangedFiles changed_files = {};
    CHECK_RUN(&fixture, &run, &changed_files, "A D/S/y.txt\nA D/x.txt\nU d/s/u.txt\nU d/u.txt\n");
    String git_lines = test_git_run(&fixture.step_arena, fixture.work_tree_path,
                                    "GIT_OPTIONAL_LOCKS=0 git status --porcelain --untracked-files=all");
    CHECK(string_equals(git_lines, string_literal("A  D/S/y.txt\nA  D/x.txt\n?? d/s/u.txt\n?? d/u.txt")));
    // Asked for under either spelling, the directory is the same one, listed as it was asked for.
    run.request.directory_path = string_literal("D");
    CHECK_RUN(&fixture, &run, &changed_files, "U D/S/u.txt\nA D/S/y.txt\nU D/u.txt\nA D/x.txt\n");
    run.request.directory_path = string_literal("d/s");
    CHECK_RUN(&fixture, &run, &changed_files, "U d/s/u.txt\n");
    run.request.directory_path = string_literal("D/S");
    CHECK_RUN(&fixture, &run, &changed_files, "U D/S/u.txt\nA D/S/y.txt\n");
    run.request.directory_path = String{};

    // A path that rule 5 keeps from being examined still is the file that the disk spells otherwise.
    test_git_run(&fixture.step_arena, fixture.work_tree_path, "git update-index --assume-unchanged a && mv a A");
    CHECK_RUN(&fixture, &run, &changed_files, "A D/S/y.txt\nA D/x.txt\nU d/s/u.txt\nU d/u.txt\n");
    test_git_run(&fixture.step_arena, fixture.work_tree_path, "git update-index --no-assume-unchanged a && mv A a");

    // The index spells a directory decomposed; the ignore rules are matched with the name read from
    // disk, as git matches them.
    CHECK(mkdir(states_absolute_path(&fixture, "\xc3\xa9"), 0755) == 0);
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "\xc3\xa9/t")), string_literal("t\n")));
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "\xc3\xa9/x.o")), string_literal("o\n")));
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, ".git/info/exclude")),
                          string_literal("\xc3\xa9/*.o\nu.txt\n")));
    String blob_id = test_git_run(&fixture.step_arena, fixture.work_tree_path, "git hash-object -w '\xc3\xa9/t'");
    StringBuilder index_info = string_builder_create(256, &fixture.step_arena);
    string_builder_append(&index_info, string_literal("100644 "));
    string_builder_append(&index_info, blob_id);
    string_builder_append(&index_info, string_literal(" 0\te\xcc\x81/t"));
    string_builder_append_byte(&index_info, 0);
    CHECK(test_file_write(test_git_path(&fixture.step_arena, fixture.root_path, "index-info"),
                          string_builder_string(&index_info)));
    test_git_run(&fixture.step_arena, fixture.work_tree_path, "git update-index -z --index-info < ../index-info");
    CHECK_RUN(&fixture, &run, &changed_files, "A D/S/y.txt\nA D/x.txt\nA e\xcc\x81/t\n");
    git_lines = test_git_run(&fixture.step_arena, fixture.work_tree_path,
                             "GIT_OPTIONAL_LOCKS=0 git -c core.quotepath=false status --porcelain --untracked-files=all");
    // git ignores x.o as well. It lists the tracked file once more as untracked under the name the disk
    // gives it, which rule 9 takes for the tracked path.
    CHECK(string_equals(git_lines, string_literal("A  D/S/y.txt\nA  D/x.txt\nA  e\xcc\x81/t\n?? \xc3\xa9/t")));
    // A third spelling of that directory, in capitals: asked for alone, it still knows the file of the other one.
    index_info.size = 0;
    string_builder_append(&index_info, string_literal("100644 "));
    string_builder_append(&index_info, blob_id);
    string_builder_append(&index_info, string_literal(" 0\t\xc3\x89/x.o"));
    string_builder_append_byte(&index_info, 0);
    CHECK(test_file_write(test_git_path(&fixture.step_arena, fixture.root_path, "index-info"),
                          string_builder_string(&index_info)));
    test_git_run(&fixture.step_arena, fixture.work_tree_path, "git update-index -z --index-info < ../index-info");
    CHECK_RUN(&fixture, &run, &changed_files, "A D/S/y.txt\nA D/x.txt\nA e\xcc\x81/t\nA \xc3\x89/x.o\n");
    run.request.directory_path = string_literal("\xc3\x89");
    CHECK_RUN(&fixture, &run, &changed_files, "A \xc3\x89/x.o\n");
    run.request.directory_path = string_literal("e\xcc\x81");
    CHECK_RUN(&fixture, &run, &changed_files, "A e\xcc\x81/t\n");
    run.request.directory_path = String{};

    // A file that the index spells decomposed has a hard link whose name comes first in the directory:
    // the link is not the tracked path.
    CHECK(mkdir(states_absolute_path(&fixture, "h"), 0755) == 0);
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "h/\xc3\xa9.txt")), string_literal("t\n")));
    test_git_run(&fixture.step_arena, fixture.work_tree_path, "ln 'h/\xc3\xa9.txt' h/a");
    index_info.size = 0;
    string_builder_append(&index_info, string_literal("100644 "));
    string_builder_append(&index_info, blob_id);
    string_builder_append(&index_info, string_literal(" 0\th/e\xcc\x81.txt"));
    string_builder_append_byte(&index_info, 0);
    CHECK(test_file_write(test_git_path(&fixture.step_arena, fixture.root_path, "index-info"),
                          string_builder_string(&index_info)));
    test_git_run(&fixture.step_arena, fixture.work_tree_path, "git update-index -z --index-info < ../index-info");
    CHECK_RUN(&fixture, &run, &changed_files,
              "A D/S/y.txt\nA D/x.txt\nA e\xcc\x81/t\nU h/a\nA h/e\xcc\x81.txt\nA \xc3\x89/x.o\n");
    git_changed_files_destroy(&changed_files);
    git_repository_close(&run.repository);
    states_fixture_destroy(&fixture);
}

// A directory that can be listed but not searched: lstat() of its names fails, and what it fails
// for is not known to be there or gone.
static void test_directory_without_search_permission() {
    if (geteuid() == 0) {
        printf("  (running as root: permissions are not tested)\n");
        return;
    }
    StatesFixture fixture = {};
    states_fixture_create(&fixture, 1);
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "d/s/gone")), string_literal("g\n")));
    test_git_run(&fixture.step_arena, fixture.work_tree_path, "git add d/s/gone && git commit -q -m second");
    String id = test_git_run(&fixture.step_arena, fixture.work_tree_path, "git rev-parse HEAD");
    CHECK(id.size == 40);
    memcpy(fixture.commit_ids[0], id.data, 40);
    CHECK(unlink(states_absolute_path(&fixture, "d/s/gone")) == 0);
    CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, "d/s/untracked")), string_literal("u\n")));
    TargetRun run = {};
    target_open(&fixture, &run);
    GitChangedFiles changed_files = {};
    CHECK_RUN(&fixture, &run, &changed_files, "R d/s/gone\nU d/s/untracked\n");
    CHECK(chmod(states_absolute_path(&fixture, "d/s"), 0600) == 0);
    CHECK_RUN(&fixture, &run, &changed_files, "V d/s/K\nV d/s/gone\nU d/s/untracked\n");
    CHECK(chmod(states_absolute_path(&fixture, "d/s"), 0755) == 0);
    CHECK_RUN(&fixture, &run, &changed_files, "R d/s/gone\nU d/s/untracked\n");
    git_changed_files_destroy(&changed_files);
    git_repository_close(&run.repository);
    states_fixture_destroy(&fixture);
}

// A scratch of every size from none to enough: a run ends TooLarge with an empty list or Ok with
// the whole list, and leaves the scratch as it found it.
static void test_scratch_of_every_size() {
    StatesFixture fixture = {};
    states_fixture_create(&fixture, 1);
    const char *paths[] = {"d/x.txt", "d/s/y.txt", "d/u.txt", "new/deep/er/f", "new/g", "a"};
    for (const char *path : paths) {
        states_make_parents(&fixture, path);
        CHECK(test_file_write(string_from_c_string(states_absolute_path(&fixture, path)), string_literal("x\r\ny\n")));
    }
    target_set_modification_time(&fixture, "a", 1000000000, 0);
    test_git_run(&fixture.step_arena, fixture.work_tree_path,
                 "git update-index --add --cacheinfo 100644,$(git hash-object -w d/x.txt),D/x.txt "
                 "--cacheinfo 100644,$(git hash-object -w d/s/y.txt),D/S/y.txt");
    TargetRun run = {};
    target_open(&fixture, &run);
    GitChangedFiles reference = {};
    run.result = git_changed_files_list(&run.repository, &run.request, &reference, nullptr);
    String expected_lines = target_lines(&fixture, run.result, &reference);
    CHECK(run.result == GitResult::Ok && reference.count >= 6);

    constexpr uint64_t SCRATCH_SIZE = 1 << 20;
    constexpr uint64_t BUFFERS_SIZE = 1 << 19;   // the two buffers a run reads files with
    arena_destroy(&run.repository.scratch);
    run.repository.scratch = arena_create(SCRATCH_SIZE);
    Arena *scratch = &run.repository.scratch;
    uint32_t failed_count = 0;
    uint32_t done_count = 0;
    bool is_valid = true;
    for (uint64_t free_size = 0; free_size <= BUFFERS_SIZE + 16384 && is_valid;
         free_size += free_size < BUFFERS_SIZE ? 65536 : 24) {
        arena_rewind(scratch, 0);
        uint64_t used_size = scratch->reserved_size - free_size;
        is_valid = arena_allocate(scratch, used_size, 1) != nullptr;
        GitChangedFiles changed_files = {};
        GitResult result = git_changed_files_list(&run.repository, &run.request, &changed_files, nullptr);
        String lines = target_lines(&fixture, result, &changed_files);
        is_valid = is_valid && scratch->used_size == used_size;
        if (result == GitResult::TooLarge) {
            is_valid = is_valid && changed_files.count == 0 && changed_files.items == nullptr && done_count == 0;
            failed_count += 1;
        } else {
            is_valid = is_valid && string_equals(lines, expected_lines);
            done_count += 1;
        }
        git_changed_files_destroy(&changed_files);
        arena_rewind(&fixture.step_arena, 0);
        expected_lines = target_lines(&fixture, GitResult::Ok, &reference);
        if (!is_valid)
            printf("  a scratch with %llu bytes free: result %u\n", (unsigned long long)free_size, (uint32_t)result);
    }
    CHECK(is_valid);
    CHECK(failed_count > 8 && done_count > 0);
    printf("  %u runs without room, %u with\n", failed_count, done_count);
    git_changed_files_destroy(&reference);
    git_repository_close(&run.repository);
    states_fixture_destroy(&fixture);
}

struct MeasureCancel {
    JobControl *control;
    uint64_t delay_nanoseconds;
    uint64_t request_nanoseconds;
};

static void *measure_cancel_thread_main(void *argument) {
    MeasureCancel *cancel = (MeasureCancel *)argument;
    uint64_t end_nanoseconds = time_now_nanoseconds() + cancel->delay_nanoseconds;
    while (time_now_nanoseconds() < end_nanoseconds) usleep(20);
    cancel->request_nanoseconds = time_now_nanoseconds();
    cancel->control->is_cancel_requested.store(true);
    return nullptr;
}

// With CX_STATES_MEASURE only: what one directory of 100 thousand entries costs, with short names
// and with names of 255 bytes that differ in their last bytes alone, and how long a run goes on
// after it was asked to stop.
static void test_measure_large_directory() {
    if (getenv("CX_STATES_MEASURE") == nullptr) return;
    constexpr uint32_t ENTRY_COUNT = 100000;
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        StatesFixture fixture = {};
        states_fixture_create(&fixture, 1);
        CHECK(mkdir(states_absolute_path(&fixture, "large"), 0755) == 0);
        int32_t directory_descriptor = open(states_absolute_path(&fixture, "large"), O_RDONLY | O_DIRECTORY);
        CHECK(directory_descriptor >= 0);
        char name[256];
        memset(name, 'n', sizeof(name));
        for (uint32_t entry = 0; entry < ENTRY_COUNT; entry += 1) {
            // Numbered so that the order of creation is not the order of the names.
            uint32_t number = (uint32_t)(((uint64_t)entry * 2654435761u) % 1000003);
            snprintf(name + (pass == 0 ? 0 : 248), 8, "%07u", number);
            int32_t descriptor = openat(directory_descriptor, name, O_WRONLY | O_CREAT, 0644);
            if (descriptor >= 0) close(descriptor);
        }
        close(directory_descriptor);
        TargetRun run = {};
        target_open(&fixture, &run);
        GitChangedFiles changed_files = {};
        uint64_t best_nanoseconds = UINT64_MAX;
        for (uint32_t round = 0; round < 5; round += 1) {
            uint64_t start_nanoseconds = time_now_nanoseconds();
            CHECK_RUN(&fixture, &run, &changed_files, "D large/\n");
            best_nanoseconds = minimum(best_nanoseconds, time_now_nanoseconds() - start_nanoseconds);
        }
        uint64_t worst_latency_nanoseconds = 0;
        uint32_t cancelled_count = 0;
        uint64_t random_state = 77;
        for (uint32_t round = 0; round < 60; round += 1) {
            JobControl control = {};
            MeasureCancel cancel = {&control, random_next(&random_state) % best_nanoseconds, 0};
            pthread_t thread;
            CHECK(pthread_create(&thread, nullptr, measure_cancel_thread_main, &cancel) == 0);
            GitResult result = git_changed_files_list(&run.repository, &run.request, &changed_files, &control);
            uint64_t end_nanoseconds = time_now_nanoseconds();
            pthread_join(thread, nullptr);
            if (result != GitResult::Cancelled) continue;
            cancelled_count += 1;
            if (end_nanoseconds > cancel.request_nanoseconds) {
                worst_latency_nanoseconds = maximum(worst_latency_nanoseconds, end_nanoseconds - cancel.request_nanoseconds);
            }
        }
        printf("  an untracked directory of %u entries, names of %s: %.1f ms; %u runs cancelled, at worst %.1f ms after the "
               "request\n",
               ENTRY_COUNT, pass == 0 ? "7 bytes" : "255 bytes that differ in the last 7", (double)best_nanoseconds / 1e6,
               cancelled_count, (double)worst_latency_nanoseconds / 1e6);
        git_changed_files_destroy(&changed_files);
        git_repository_close(&run.repository);
        states_fixture_destroy(&fixture);
    }
}

// With CX_STATES_MEASURE only: a million tracked paths in a thousand directories, none of them on
// disk, then with their directories on disk and empty.
static void test_measure_million_paths() {
    if (getenv("CX_STATES_MEASURE") == nullptr) return;
    StatesFixture fixture = {};
    states_fixture_create(&fixture, 1);
    test_git_run(&fixture.step_arena, fixture.work_tree_path,
                 "awk 'BEGIN { for (d = 0; d < 1000; d++) for (f = 0; f < 1000; f++) "
                 "printf \"100644 e69de29bb2d1d6434b8b29ae775ad8c2e48c5391 0\\tm%%03d/f%%03d\\n\", d, f }' | "
                 "git update-index --index-info && git hash-object -w -t blob /dev/null && git commit -q -m million");
    Arena arena = arena_create(1ull << 30);
    GitRepository repository = {};
    CHECK(git_repository_open(&repository, fixture.work_tree_path) == GitResult::Ok);
    GitObjectId commit_id =
        test_git_rev_parse(&fixture.step_arena, fixture.work_tree_path, repository.object_id_size, "HEAD");
    GitCommit commit = {};
    GitTreeFile *base_files = nullptr;
    GitChangedFilesRequest request = {};
    CHECK(git_commit_read(&repository, commit_id, &arena, &commit) == GitResult::Ok);
    CHECK(git_tree_list_files(&repository, commit.tree_id, &arena, &base_files, &request.base_file_count, nullptr) ==
          GitResult::Ok);
    request.base_files = base_files;
    request.hashed_file_size_limit = UINT64_MAX;
    request.hashed_size_limit = UINT64_MAX;
    CHECK(request.base_file_count == 1000003);
    GitChangedFiles changed_files = {};
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        if (pass == 1) {
            test_git_run(&fixture.step_arena, fixture.work_tree_path,
                         "awk 'BEGIN { for (d = 0; d < 1000; d++) printf \"m%%03d\\n\", d }' | xargs mkdir");
        }
        uint64_t best_nanoseconds = UINT64_MAX;
        uint64_t system_call_count = 0;
        for (uint32_t round = 0; round < 3; round += 1) {
            uint64_t count_before = git_system_call_count.load();
            uint64_t start_nanoseconds = time_now_nanoseconds();
            GitResult result = git_changed_files_list(&repository, &request, &changed_files, nullptr);
            best_nanoseconds = minimum(best_nanoseconds, time_now_nanoseconds() - start_nanoseconds);
            system_call_count = git_system_call_count.load() - count_before;
            CHECK(result == GitResult::Ok && changed_files.count == 1000000 && !changed_files.is_truncated);
        }
        printf("  a million tracked paths, %s: %.1f ms, %llu system calls, scratch left at %llu bytes\n",
               pass == 0 ? "their directories not on disk" : "their directories on disk and empty",
               (double)best_nanoseconds / 1e6, (unsigned long long)system_call_count,
               (unsigned long long)repository.scratch.used_size);
    }
    git_changed_files_destroy(&changed_files);
    git_repository_close(&repository);
    arena_destroy(&arena);
    states_fixture_destroy(&fixture);
}

// Random work tree states against the git program. CX_STATES_SEED and CX_STATES_STATES choose
// another sequence and its length; CX_STATES_KEEP keeps the fixtures.
static void test_random_states() {
    const char *seed_text = getenv("CX_STATES_SEED");
    const char *count_text = getenv("CX_STATES_STATES");
    uint64_t first_seed = seed_text != nullptr ? strtoull(seed_text, nullptr, 10) : 1;
    uint64_t state_count = count_text != nullptr ? strtoull(count_text, nullptr, 10) : 120;
    uint64_t departure_counts[(uint32_t)StatesReason::Count] = {};
    uint64_t done_count = 0;
    for (uint64_t seed = first_seed; done_count < state_count; seed += 1) {
        StatesFixture fixture = {};
        states_fixture_create(&fixture, seed);
        fixture.is_kept = getenv("CX_STATES_KEEP") != nullptr;
        GitChangedFiles warm = {};
        for (uint32_t step = 0; step < 40 && done_count < state_count; step += 1) {
            done_count += 1;
            uint64_t failure_count = test_failure_count;
            bool is_step_right = states_step(&fixture, &warm, departure_counts);
            // What test_git_changed_files_states.h says about the links, looked at after every step.
            bool are_links_inside = test_directory_links_stay_inside(fixture.root_path);
            CHECK(are_links_inside);
            if (is_step_right && are_links_inside && test_failure_count == failure_count) continue;
            printf("  seed %llu step %u\n", (unsigned long long)seed, step);
            break;
        }
        git_changed_files_destroy(&warm);
        states_fixture_destroy(&fixture);
    }
    printf("  %llu states, %llu of them not compared (git refuses them, or reads a skipped .gitignore from the index); "
           "paths listed otherwise than by git, by rule:\n",
           (unsigned long long)done_count, (unsigned long long)departure_counts[(uint32_t)StatesReason::AsGit]);
    for (uint32_t reason = 1; reason < (uint32_t)StatesReason::Count; reason += 1) {
        printf("    %-48s %6llu\n", STATES_REASON_NAMES[reason], (unsigned long long)departure_counts[reason]);
    }
}

int main() {
    Arena arena = arena_create(1 << 20);
    String home_path = test_directory_create(&arena);
    test_git_environment_set(home_path);
    test_git_end_test("");
    test_directory_listing_that_breaks_off();
    test_git_end_test("test_directory_listing_that_breaks_off");
    test_index_times_in_whole_seconds();
    test_git_end_test("test_index_times_in_whole_seconds");
    test_sizes_hard_links_and_hashed_files();
    test_git_end_test("test_sizes_hard_links_and_hashed_files");
    test_directory_spelled_in_two_ways();
    test_git_end_test("test_directory_spelled_in_two_ways");
    test_directory_without_search_permission();
    test_git_end_test("test_directory_without_search_permission");
    test_scratch_of_every_size();
    test_git_end_test("test_scratch_of_every_size");
    test_measure_large_directory();
    test_git_end_test("test_measure_large_directory");
    test_measure_million_paths();
    test_git_end_test("test_measure_million_paths");
    test_random_states();
    test_git_end_test("test_random_states");
    test_directory_remove(home_path);
    arena_destroy(&arena);
    return test_finish("git_changed_files_states");
}
