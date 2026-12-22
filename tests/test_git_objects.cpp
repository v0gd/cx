#include <CommonCrypto/CommonDigest.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "git/git_file.h"
#include "test_git_fixture.h"

// Every fixture lies below `test_root`; `test_arena` holds paths and oracle answers of one test.
static Arena test_arena;
static String test_root;

static void test_print_id(const char *label, GitObjectId id, uint32_t object_id_size) {
    uint8_t digits[2 * GIT_SHA256_SIZE];
    git_object_id_format(id, object_id_size, digits);
    printf("  %s %.*s\n", label, (int)(2 * object_id_size), (const char *)digits);
}

// Reads every object the oracle lists through `repository`: header and content. False, with the
// first object that differs printed, unless all of them are what the git program says.
static bool test_objects_equal(GitRepository *repository, const TestGitObject *objects, uint32_t object_count) {
    for (uint32_t object_index = 0; object_index < object_count; object_index += 1) {
        const TestGitObject *object = &objects[object_index];
        uint64_t arena_mark = test_arena.used_size;
        GitObjectKind kind = GitObjectKind::None;
        uint64_t size = 0;
        GitResult header_result = git_object_read_header(repository, object->id, &kind, &size);
        bool is_equal = header_result == GitResult::Ok && kind == object->kind && size == object->content.size &&
                        repository->scratch.used_size == 0;
        String content = {};
        GitResult read_result = git_object_read(repository, object->id, UINT64_MAX, &test_arena, &kind, &content, nullptr);
        is_equal = is_equal && read_result == GitResult::Ok && kind == object->kind &&
                   string_equals(content, object->content) && repository->scratch.used_size == 0;
        arena_rewind(&test_arena, arena_mark);
        if (!is_equal) {
            test_print_id("object differs:", object->id, repository->object_id_size);
            printf("  header result %u, read result %u, kind %u, size %llu\n", (uint32_t)header_result,
                   (uint32_t)read_result, (uint32_t)kind, (unsigned long long)size);
            return false;
        }
    }
    return true;
}

// Compares git_tree_read of one tree with `git ls-tree -z`.
static bool test_tree_equals_git(GitRepository *repository, GitObjectId tree_id) {
    uint64_t arena_mark = test_arena.used_size;
    uint32_t id_size = repository->object_id_size;
    uint8_t digits[2 * GIT_SHA256_SIZE + 1] = {};
    git_object_id_format(tree_id, id_size, digits);
    String listing = {};
    char command[256];
    snprintf(command, sizeof(command), "git ls-tree -z %s", (const char *)digits);
    test_git_command_run(&test_arena, repository->work_tree_path, string_from_c_string(command), 1 << 22, &listing);
    GitTreeEntry *entries = nullptr;
    uint32_t entry_count = 0;
    bool is_equal = git_tree_read(repository, tree_id, &test_arena, &entries, &entry_count) == GitResult::Ok &&
                    repository->scratch.used_size == 0;
    uint64_t offset = 0;
    uint32_t entry_index = 0;
    while (is_equal && offset < listing.size) {
        // "<mode> <kind> <object id>", a tab character, the name and a zero byte.
        uint64_t end_offset = string_find_byte(listing, 0, offset);
        uint64_t tab_offset = string_find_byte(listing, '\t', offset);
        uint64_t mode_end_offset = string_find_byte(listing, ' ', offset);
        uint64_t mode = 0;
        for (uint64_t digit_offset = offset; digit_offset < mode_end_offset; digit_offset += 1) {
            mode = mode * 8 + (uint64_t)(listing.data[digit_offset] - '0');
        }
        GitObjectId id = test_git_id(string_slice(listing, tab_offset - 2 * (uint64_t)id_size, tab_offset), id_size);
        is_equal = entry_index < entry_count && entries[entry_index].mode == mode &&
                   git_object_id_equals(entries[entry_index].id, id) &&
                   string_equals(entries[entry_index].name, string_slice(listing, tab_offset + 1, end_offset));
        entry_index += 1;
        offset = end_offset + 1;
    }
    is_equal = is_equal && entry_index == entry_count;
    if (!is_equal) test_print_id("tree differs:", tree_id, id_size);
    arena_rewind(&test_arena, arena_mark);
    return is_equal;
}

// Compares git_commit_read of one commit with `git show -s`.
static bool test_commit_equals_git(GitRepository *repository, GitObjectId commit_id) {
    uint64_t arena_mark = test_arena.used_size;
    uint32_t id_size = repository->object_id_size;
    uint64_t digit_count = 2 * (uint64_t)id_size;
    uint8_t digits[2 * GIT_SHA256_SIZE + 1] = {};
    git_object_id_format(commit_id, id_size, digits);
    String shown = test_git_run(&test_arena, repository->work_tree_path, "git show -s --format='%%T %%ct %%P%%n%%s' %s",
                                (const char *)digits);
    GitCommit commit;
    bool is_equal =
        git_commit_read(repository, commit_id, &test_arena, &commit) == GitResult::Ok && repository->scratch.used_size == 0;
    uint64_t line_end_offset = string_find_byte(shown, '\n', 0);
    if (line_end_offset == INVALID_OFFSET) line_end_offset = shown.size;
    String first_line = string_slice(shown, 0, line_end_offset);
    String summary = string_slice(shown, line_end_offset + 1, shown.size);
    uint64_t time_end_offset = string_find_byte(first_line, ' ', digit_count + 1);
    if (time_end_offset == INVALID_OFFSET) time_end_offset = first_line.size;
    uint64_t committer_time = 0;
    is_equal = is_equal &&
               string_parse_uint64(string_slice(first_line, digit_count + 1, time_end_offset), &committer_time) &&
               commit.committer_time_seconds == (int64_t)committer_time &&
               git_object_id_equals(commit.tree_id, test_git_id(string_slice(first_line, 0, digit_count), id_size)) &&
               string_equals(commit.summary, string_trim(summary));
    uint64_t offset = time_end_offset + 1;
    uint32_t parent_index = 0;
    while (is_equal && offset < first_line.size) {
        GitObjectId parent_id = test_git_id(string_slice(first_line, offset, offset + digit_count), id_size);
        is_equal = parent_index < commit.parent_count && git_object_id_equals(commit.parent_ids[parent_index], parent_id);
        parent_index += 1;
        offset += digit_count + 1;
    }
    is_equal = is_equal && parent_index == commit.parent_count;
    if (!is_equal) test_print_id("commit differs:", commit_id, id_size);
    arena_rewind(&test_arena, arena_mark);
    return is_equal;
}

// Compares git_tree_list_files and git_tree_find_path for the tree of `revision` with
// `git ls-tree -r -z`, which lists the files in the order of their paths.
static bool test_tree_files_equal_git(GitRepository *repository, const char *revision) {
    uint64_t arena_mark = test_arena.used_size;
    uint32_t id_size = repository->object_id_size;
    String path = repository->work_tree_path;
    GitObjectId tree_id = test_git_id(test_git_run(&test_arena, path, "git rev-parse '%s^{tree}'", revision), id_size);
    String listing = {};
    char command[256];
    snprintf(command, sizeof(command), "git ls-tree -r -z '%s'", revision);
    test_git_command_run(&test_arena, path, string_from_c_string(command), 64 << 20, &listing);
    GitTreeFile *files = nullptr;
    uint32_t file_count = 0;
    bool is_equal = git_tree_list_files(repository, tree_id, &test_arena, &files, &file_count, nullptr) == GitResult::Ok &&
                    repository->scratch.used_size == 0;
    uint64_t offset = 0;
    uint32_t file_index = 0;
    while (is_equal && offset < listing.size) {
        uint64_t end_offset = string_find_byte(listing, 0, offset);
        uint64_t tab_offset = string_find_byte(listing, '\t', offset);
        uint64_t mode_end_offset = string_find_byte(listing, ' ', offset);
        uint64_t mode = 0;
        for (uint64_t digit_offset = offset; digit_offset < mode_end_offset; digit_offset += 1) {
            mode = mode * 8 + (uint64_t)(listing.data[digit_offset] - '0');
        }
        GitObjectId id = test_git_id(string_slice(listing, tab_offset - 2 * (uint64_t)id_size, tab_offset), id_size);
        String file_path = string_slice(listing, tab_offset + 1, end_offset);
        is_equal = file_index < file_count && files[file_index].mode == mode &&
                   git_object_id_equals(files[file_index].id, id) && string_equals(files[file_index].path, file_path);
        is_equal = is_equal && git_tree_files_find(files, file_count, file_path) == file_index;
        // Every 16th file is also looked up by its path, and so is the directory it lies in.
        if (is_equal && file_index % 16 == 0) {
            uint64_t find_mark = test_arena.used_size;
            GitTreeEntry entry;
            is_equal = git_tree_find_path(repository, tree_id, file_path, &test_arena, &entry) == GitResult::Ok &&
                       entry.mode == mode && git_object_id_equals(entry.id, id) &&
                       string_equals(entry.name, path_file_name(file_path)) && repository->scratch.used_size == 0;
            String directory = path_directory(file_path);
            if (is_equal && directory.size > 0) {
                is_equal = git_tree_find_path(repository, tree_id, directory, &test_arena, &entry) == GitResult::Ok &&
                           entry.mode == GIT_MODE_DIRECTORY && string_equals(entry.name, path_file_name(directory));
            }
            arena_rewind(&test_arena, find_mark);
        }
        if (!is_equal) printf("  file %u differs: %.*s\n", file_index, (int)file_path.size, (const char *)file_path.data);
        file_index += 1;
        offset = end_offset + 1;
    }
    is_equal = is_equal && file_index == file_count;
    is_equal = is_equal && git_tree_files_find(files, file_count, string_literal("no/such/file")) == INVALID_INDEX;
    arena_rewind(&test_arena, arena_mark);
    return is_equal;
}

constexpr uint32_t TEST_PARSED_OBJECT_COUNT_FULL = 40;
constexpr uint32_t TEST_PARSED_OBJECT_COUNT_BRIEF = 3;

// Compares everything the reader says about the objects of a repository with the git program:
// every object, the first `parsed_object_count` trees and commits in their parsed form, and the
// files of HEAD.
static bool test_repository_equals_git(GitRepository *repository,
                                       uint32_t parsed_object_count = TEST_PARSED_OBJECT_COUNT_BRIEF) {
    uint64_t arena_mark = test_arena.used_size;
    TestGitObject *objects = nullptr;
    uint32_t object_count = 0;
    test_git_objects_read(&test_arena, repository->work_tree_path, repository->object_id_size, &objects, &object_count);
    bool is_equal = object_count > 0 && test_objects_equal(repository, objects, object_count);
    uint32_t tree_count = 0;
    uint32_t commit_count = 0;
    for (uint32_t object_index = 0; object_index < object_count && is_equal; object_index += 1) {
        if (objects[object_index].kind == GitObjectKind::Tree && tree_count < parsed_object_count) {
            is_equal = test_tree_equals_git(repository, objects[object_index].id);
            tree_count += 1;
        }
        if (objects[object_index].kind == GitObjectKind::Commit && commit_count < parsed_object_count) {
            is_equal = test_commit_equals_git(repository, objects[object_index].id);
            commit_count += 1;
        }
    }
    is_equal = is_equal && test_tree_files_equal_git(repository, "HEAD");
    arena_rewind(&test_arena, arena_mark);
    return is_equal;
}

static bool test_path_equals_git(String path) {
    GitRepository repository;
    bool is_equal = git_repository_open(&repository, path) == GitResult::Ok &&
                    test_repository_equals_git(&repository, TEST_PARSED_OBJECT_COUNT_FULL);
    git_repository_close(&repository);
    return is_equal;
}

// A repository `name` below the test root with a history of 25 commits over files of several kinds
// and sizes, in directories whose names test the order of trees. All its objects are loose.
static String test_history_create(const char *name, const char *init_options) {
    String path = test_git_path(&test_arena, test_root, name);
    test_git_run(&test_arena, test_root, "git init -q -b main %s '%s'", init_options, name);
    test_git_run(
        &test_arena, path,
        "mkdir -p src/deep/er docs foo 'with space' && seq 1 3000 > src/big.txt && seq 1 500 > docs/notes.txt && "
        "echo leaf > src/deep/er/leaf.c && echo a > foo/inner && echo b > foo.c && echo c > foo-bar && : > empty && "
        "echo d > 'with space/caf\xC3\xA9.txt' && printf '#!/bin/sh\\n' > run.sh && chmod +x run.sh && ln -s docs/notes.txt link && "
        "git add . && git commit -q -m 'commit 0'");
    test_git_run(
        &test_arena, path,
        "i=1; while [ $i -le 24 ]; do echo \"change $i\" >> src/big.txt; sed -i '' \"${i}s/.*/changed in $i/\" docs/notes.txt; "
        "echo $i > src/deep/er/file$((i %% 5)).c; git add -A; "
        "GIT_COMMITTER_DATE=\"$((1700000000 + i * 60)) +0000\" git commit -q -m \"commit $i\" -m 'body of the message'; "
        "i=$((i + 1)); done");
    test_git_run(
        &test_arena, path,
        "git tag -a -m 'annotated tag' v1 HEAD~3 && git tag -a -m 'tag of a tag' v1-again v1 && git branch side HEAD~5");
    return path;
}

static void test_loose_objects() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_history_create("loose", "");
    CHECK(test_git_status(&test_arena, path, "ls .git/objects/pack/*.pack") != 0);
    CHECK(test_path_equals_git(path));
    arena_rewind(&test_arena, arena_mark);
}

// A copy of a fixture repository under a new name below the test root.
static String test_repository_copy(const char *source_name, const char *name) {
    test_git_run(&test_arena, test_root, "cp -R '%s' '%s'", source_name, name);
    return test_git_path(&test_arena, test_root, name);
}

// The longest delta chain among the packed objects, as `git verify-pack -v` counts it.
static uint64_t test_delta_depth_maximum(String path) {
    String depth = test_git_run(&test_arena, path,
                                "git verify-pack -v .git/objects/pack/*.idx | "
                                "awk 'NF == 7 && $6 > m { m = $6 } END { print m + 0 }'");
    uint64_t value = 0;
    CHECK(string_parse_uint64(depth, &value));
    return value;
}

static void test_packed_objects() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_copy("loose", "packed");
    test_git_run(&test_arena, path, "git gc -q --aggressive --prune=now");
    CHECK(test_git_status(&test_arena, path, "ls .git/objects/[0-9a-f][0-9a-f]") != 0);
    CHECK(test_delta_depth_maximum(path) >= 10);
    CHECK(test_path_equals_git(path));

    // The same objects again with the cache of delta bases warm, and after it was emptied.
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(test_repository_equals_git(&repository));
    CHECK(repository.delta_cache_entry_count > 0 && repository.open_pack_count == 1);
    CHECK(test_repository_equals_git(&repository));
    git_repository_close(&repository);

    // Reference deltas: the base is named by its object id.
    path = test_repository_copy("loose", "reference-deltas");
    test_git_run(&test_arena, path, "git -c repack.useDeltaBaseOffset=false repack -a -d -f -q --depth=20 --window=20");
    String delta_offset =
        test_git_run(&test_arena, path, "git verify-pack -v .git/objects/pack/*.idx | awk 'NF == 7 { print $5; exit }'");
    String pack_content;
    test_file_read(test_git_run(&test_arena, path, "ls \"$PWD\"/.git/objects/pack/*.pack"), &test_arena, &pack_content);
    uint64_t offset = 0;
    CHECK(string_parse_uint64(delta_offset, &offset) && offset < pack_content.size);
    CHECK(((pack_content.data[offset] >> 4) & 7) == 7);
    CHECK(test_delta_depth_maximum(path) >= 5);
    CHECK(test_path_equals_git(path));

    // Offset deltas, and an index file whose offsets above 16 are stored in its table of 64-bit offsets.
    path = test_repository_copy("loose", "large-offsets");
    test_git_run(&test_arena, path, "git repack -a -d -f -q --depth=20 --window=20");
    delta_offset =
        test_git_run(&test_arena, path, "git verify-pack -v .git/objects/pack/*.idx | awk 'NF == 7 { print $5; exit }'");
    test_file_read(test_git_run(&test_arena, path, "ls \"$PWD\"/.git/objects/pack/*.pack"), &test_arena, &pack_content);
    CHECK(string_parse_uint64(delta_offset, &offset) && offset < pack_content.size);
    CHECK(((pack_content.data[offset] >> 4) & 7) == 6);
    String index_size_before = test_git_run(&test_arena, path, "stat -f %%z .git/objects/pack/*.idx");
    test_git_run(&test_arena, path,
                 "pack=$(ls .git/objects/pack/*.pack) && rm -f .git/objects/pack/*.idx && "
                 "git index-pack --index-version=2,16 $pack >/dev/null");
    String index_size_after = test_git_run(&test_arena, path, "stat -f %%z .git/objects/pack/*.idx");
    String object_count_text = test_git_run(&test_arena, path, "git count-objects -v | awk '/^in-pack/ { print $2 }'");
    uint64_t size_before = 0;
    uint64_t size_after = 0;
    uint64_t object_count = 0;
    CHECK(string_parse_uint64(index_size_before, &size_before) && string_parse_uint64(index_size_after, &size_after) &&
          string_parse_uint64(object_count_text, &object_count));
    CHECK(size_after == size_before + 8 * (object_count - 1));
    CHECK(test_path_equals_git(path));
    arena_rewind(&test_arena, arena_mark);
}

static void test_many_packs() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_copy("loose", "many-packs");
    uint32_t pack_count = GIT_OPEN_PACK_LIMIT + 6;
    test_git_run(
        &test_arena, path,
        "git repack -q -d && i=1; while [ $i -lt %u ]; do echo \"pack $i\" >> src/big.txt; echo $i > docs/in-pack-$i; "
        "git add -A; git commit -q -m \"pack $i\"; git repack -q -d; i=$((i + 1)); done",
        pack_count);
    test_git_run(&test_arena, path, "echo loose >> src/big.txt && git add -A && git commit -q -m 'loose again'");
    String counted = test_git_run(&test_arena, path, "ls .git/objects/pack/*.pack | wc -l | tr -d ' '");
    uint64_t counted_packs = 0;
    CHECK(string_parse_uint64(counted, &counted_packs) && counted_packs == pack_count);
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(repository.packs.count == pack_count && repository.open_pack_count == 0);
    CHECK(test_repository_equals_git(&repository));
    CHECK(repository.open_pack_count == GIT_OPEN_PACK_LIMIT);
    CHECK(test_repository_equals_git(&repository));
    CHECK(repository.open_pack_count == GIT_OPEN_PACK_LIMIT);

    // `git gc` replaces all packs by one while the repository is open: the slots are given up and
    // one is used again.
    test_git_run(&test_arena, path, "git gc -q --prune=now");
    CHECK(test_repository_equals_git(&repository));
    CHECK(repository.packs.count == pack_count && repository.open_pack_count == 1);
    uint32_t used_slot_count = 0;
    for (uint64_t pack_index = 0; pack_index < repository.packs.count; pack_index += 1) {
        used_slot_count += repository.packs.items[pack_index].is_in_use ? 1 : 0;
    }
    CHECK(used_slot_count == 1);

    // New commits, loose at first, then packed with everything else, then in a pack of their own.
    test_git_run(&test_arena, path, "echo more >> docs/notes.txt && git add -A && git commit -q -m more");
    CHECK(test_repository_equals_git(&repository));
    test_git_run(&test_arena, path, "git repack -a -d -q -f && git prune-packed -q");
    CHECK(test_repository_equals_git(&repository));
    test_git_run(&test_arena, path,
                 "echo even more >> docs/notes.txt && git add -A && git commit -q -m 'even more' && git repack -q -d");
    CHECK(test_repository_equals_git(&repository));
    CHECK(repository.open_pack_count == 2 && repository.scratch.used_size == 0);
    uint64_t repository_arena_used_size = repository.arena.used_size;
    for (uint32_t round = 0; round < 3; round += 1) {
        test_git_run(&test_arena, path,
                     "echo round %u >> docs/notes.txt && git add -A && git commit -q -m round && git gc -q --prune=now",
                     round);
        CHECK(test_repository_equals_git(&repository));
    }
    CHECK(repository.arena.used_size == repository_arena_used_size);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_alternates() {
    uint64_t arena_mark = test_arena.used_size;
    String first_path = test_repository_copy("packed", "alternate-first");
    test_git_run(&test_arena, test_root, "git clone -q --shared alternate-first alternate-second");
    String second_path = test_git_path(&test_arena, test_root, "alternate-second");
    test_git_run(&test_arena, second_path, "echo second > second.txt && git add . && git commit -q -m 'in the second'");
    String alternates = test_git_run(&test_arena, second_path, "cat .git/objects/info/alternates");
    CHECK(string_equals(alternates, test_git_path(&test_arena, first_path, ".git/objects")));

    // The third repository has no object of its own: a relative path leads to the second, whose
    // absolute path leads to the first. Lines that name nothing are passed over.
    test_git_run(&test_arena, test_root, "git init -q -b main alternate-third");
    String third_path = test_git_path(&test_arena, test_root, "alternate-third");
    test_git_run(&test_arena, third_path,
                 "printf '# comment\\n\\n/nowhere/objects\\n../../../alternate-second/.git/objects\\n"
                 "\"../../../alternate-second/.git/\\\\157bjects\"\\n../../../alternate-third/.git/objects\\n'"
                 " > .git/objects/info/alternates");
    test_git_run(&test_arena, third_path,
                 "git -C ../alternate-second rev-parse HEAD > .git/refs/heads/main && git reset -q --hard");
    test_git_run(&test_arena, third_path, "echo third > third.txt && git add . && git commit -q -m 'in the third'");
    GitRepository repository;
    CHECK(git_repository_open(&repository, third_path) == GitResult::Ok);
    CHECK(repository.object_directory_count == 3);
    CHECK(string_equals(repository.object_directory_paths[0], test_git_path(&test_arena, third_path, ".git/objects")));
    CHECK(string_equals(repository.object_directory_paths[1], test_git_path(&test_arena, second_path, ".git/objects")));
    CHECK(string_equals(repository.object_directory_paths[2], test_git_path(&test_arena, first_path, ".git/objects")));
    CHECK(test_repository_equals_git(&repository));
    // Packs of an alternate that are replaced are noticed like those of the repository itself.
    test_git_run(&test_arena, first_path, "git repack -a -d -f -q --depth=5");
    test_git_run(&test_arena, second_path, "git repack -d -q");
    CHECK(test_repository_equals_git(&repository));
    git_repository_close(&repository);

    // Alternates that lead in a circle, and more of them than the table holds.
    test_git_run(&test_arena, first_path, "echo '%s/.git/objects' > .git/objects/info/alternates",
                 (const char *)third_path.data);
    CHECK(git_repository_open(&repository, third_path) == GitResult::Ok);
    CHECK(repository.object_directory_count == 3);
    CHECK(test_repository_equals_git(&repository));
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root,
                 "mkdir crowd && i=0; while [ $i -lt %u ]; do mkdir crowd/$i; echo \"$PWD/crowd/$i\"; i=$((i + 1)); done"
                 " > alternate-third/.git/objects/info/alternates",
                 GIT_OBJECT_DIRECTORY_LIMIT);
    CHECK(git_repository_open(&repository, third_path) == GitResult::LimitExceeded);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// An alternates file of a megabyte that names nothing: refused before it is worked through.
static void test_alternates_flood() {
    uint64_t arena_mark = test_arena.used_size;
    String third_path = test_git_path(&test_arena, test_root, "alternate-third");
    GitRepository repository;
    test_git_run(&test_arena, test_root, "printf 'nowhere\\n#\\n\\n' > alternate-third/.git/objects/info/alternates");
    CHECK(git_repository_open(&repository, third_path) == GitResult::Ok && repository.object_directory_count == 1);
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root, "yes nowhere | head -n 1024 > alternate-third/.git/objects/info/alternates");
    CHECK(git_repository_open(&repository, third_path) == GitResult::Ok && repository.object_directory_count == 1);
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root, "yes nowhere | head -c 1000000 > alternate-third/.git/objects/info/alternates");
    uint64_t system_call_count_before = git_system_call_count.load();
    CHECK(git_repository_open(&repository, third_path) == GitResult::LimitExceeded);
    CHECK(git_system_call_count.load() - system_call_count_before < 20000);
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root, "yes nowhere | head -c 2000000 > alternate-third/.git/objects/info/alternates");
    CHECK(git_repository_open(&repository, third_path) != GitResult::Ok);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_sha256_objects() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_history_create("sha256", "--object-format=sha256");
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(repository.object_id_size == GIT_SHA256_SIZE);
    CHECK(test_repository_equals_git(&repository));
    test_git_run(&test_arena, path, "git gc -q --aggressive --prune=now");
    CHECK(test_delta_depth_maximum(path) >= 10);
    CHECK(test_repository_equals_git(&repository));
    test_git_run(&test_arena, path, "git -c repack.useDeltaBaseOffset=false repack -a -d -f -q");
    CHECK(test_repository_equals_git(&repository));
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// A pack and its index file put together by the test, entry by entry, so that it can hold what the
// git program refuses to write: deltas whose base is elsewhere, and every kind of damage.
constexpr uint32_t TEST_PACK_ENTRY_LIMIT = 8192;
constexpr uint8_t TEST_PACK_TYPE_OFFSET_DELTA = 6;
constexpr uint8_t TEST_PACK_TYPE_REFERENCE_DELTA = 7;

struct TestPack {
    StringBuilder bytes;
    GitObjectId ids[TEST_PACK_ENTRY_LIMIT];
    uint64_t offsets[TEST_PACK_ENTRY_LIMIT];
    uint32_t entry_count;
};

static GitObjectId test_sha1(String first, String second) {
    GitObjectId id = {};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_SHA1_CTX context;
    CC_SHA1_Init(&context);
    CC_SHA1_Update(&context, first.data, (CC_LONG)first.size);
    CC_SHA1_Update(&context, second.data, (CC_LONG)second.size);
    CC_SHA1_Final(id.bytes, &context);
#pragma clang diagnostic pop
    return id;
}

static GitObjectId test_object_id(const char *kind_name, String content) {
    uint8_t header_bytes[64];
    StringBuilder header = {header_bytes, 0, sizeof(header_bytes), false};
    string_builder_append(&header, string_from_c_string(kind_name));
    string_builder_append_byte(&header, ' ');
    string_builder_append_uint64(&header, content.size);
    string_builder_append_byte(&header, 0);
    return test_sha1(string_builder_string(&header), content);
}

// An object id that names no object: for entries whose content is never meant to be read.
static GitObjectId test_fake_id(uint32_t number) {
    GitObjectId id = {};
    memset(id.bytes, 0xee, GIT_SHA1_SIZE);
    id.bytes[0] = (uint8_t)(number * 37);
    id.bytes[18] = (uint8_t)(number >> 8);
    id.bytes[19] = (uint8_t)number;
    return id;
}

static void test_big_endian_append(StringBuilder *bytes, uint64_t value, uint32_t byte_count) {
    for (uint32_t byte_index = 0; byte_index < byte_count; byte_index += 1) {
        string_builder_append_byte(bytes, (uint8_t)(value >> (8 * (byte_count - 1 - byte_index))));
    }
}

// The header's count of entries is filled in when the pack is written.
static TestPack *test_pack_create(uint64_t capacity) {
    TestPack *pack = (TestPack *)arena_allocate(&test_arena, sizeof(TestPack), alignof(TestPack));
    pack->bytes = string_builder_create(capacity, &test_arena);
    string_builder_append(&pack->bytes, string_literal("PACK"));
    test_big_endian_append(&pack->bytes, 2, 4);
    test_big_endian_append(&pack->bytes, 0, 4);
    return pack;
}

static String test_deflate(String data) {
    uLongf size = compressBound((uLong)data.size);
    uint8_t *bytes = arena_allocate(&test_arena, size, 1);
    int32_t status = compress2(bytes, &size, data.data, (uLong)data.size, 6);
    ASSERT(status == Z_OK);
    return String{bytes, size};
}

// Appends an entry: the header with `type` and `claimed_size`, then `link` (what a delta entry
// names its base with) and `stream` as they are. Returns the index of the entry.
static uint32_t test_pack_add_stream(TestPack *pack, GitObjectId id, uint8_t type, uint64_t claimed_size, String link,
                                     String stream) {
    ASSERT(pack->entry_count < TEST_PACK_ENTRY_LIMIT);
    uint32_t entry_index = pack->entry_count;
    pack->ids[entry_index] = id;
    pack->offsets[entry_index] = pack->bytes.size;
    pack->entry_count += 1;
    uint8_t byte = (uint8_t)(((uint64_t)type << 4) | (claimed_size & 15));
    claimed_size >>= 4;
    while (claimed_size != 0) {
        string_builder_append_byte(&pack->bytes, byte | 0x80);
        byte = claimed_size & 0x7f;
        claimed_size >>= 7;
    }
    string_builder_append_byte(&pack->bytes, byte);
    string_builder_append(&pack->bytes, link);
    string_builder_append(&pack->bytes, stream);
    return entry_index;
}

static uint32_t test_pack_add_object(TestPack *pack, const char *kind_name, String content) {
    return test_pack_add_stream(pack, test_object_id(kind_name, content),
                                (uint8_t)test_git_kind(string_from_c_string(kind_name)), content.size, String{},
                                test_deflate(content));
}

// The distance to the base of an offset delta, in the form the pack stores it.
static String test_offset_link(uint64_t distance) {
    uint8_t reversed[10];
    uint32_t count = 0;
    reversed[count] = distance & 0x7f;
    count += 1;
    distance >>= 7;
    while (distance != 0) {
        distance -= 1;
        reversed[count] = (uint8_t)(0x80 | (distance & 0x7f));
        count += 1;
        distance >>= 7;
    }
    uint8_t *bytes = arena_allocate(&test_arena, count, 1);
    for (uint32_t index = 0; index < count; index += 1) bytes[index] = reversed[count - 1 - index];
    return String{bytes, count};
}

static void test_delta_size_append(StringBuilder *delta, uint64_t size) {
    while (size >= 0x80) {
        string_builder_append_byte(delta, (uint8_t)(0x80 | (size & 0x7f)));
        size >>= 7;
    }
    string_builder_append_byte(delta, (uint8_t)size);
}

// A delta that turns `base` into `result`: the bytes they start with in common are copied from the
// base, the rest is put in.
static String test_delta_create(String base, String result) {
    StringBuilder delta = string_builder_create(result.size + result.size / 100 + 64, &test_arena);
    test_delta_size_append(&delta, base.size);
    test_delta_size_append(&delta, result.size);
    uint64_t common_size = 0;
    while (common_size < base.size && common_size < result.size && base.data[common_size] == result.data[common_size])
        common_size += 1;
    for (uint64_t offset = 0; offset < common_size;) {
        uint64_t copy_size = minimum<uint64_t>(common_size - offset, 0xffffff);
        string_builder_append_byte(&delta, 0xff);
        test_big_endian_append(&delta, __builtin_bswap32((uint32_t)offset), 4);
        string_builder_append_byte(&delta, (uint8_t)copy_size);
        string_builder_append_byte(&delta, (uint8_t)(copy_size >> 8));
        string_builder_append_byte(&delta, (uint8_t)(copy_size >> 16));
        offset += copy_size;
    }
    for (uint64_t offset = common_size; offset < result.size;) {
        uint64_t insert_size = minimum<uint64_t>(result.size - offset, 127);
        string_builder_append_byte(&delta, (uint8_t)insert_size);
        string_builder_append(&delta, string_slice(result, offset, offset + insert_size));
        offset += insert_size;
    }
    ASSERT(!delta.is_truncated);
    return string_builder_string(&delta);
}

static uint32_t test_pack_add_offset_delta(TestPack *pack, uint32_t base_entry_index, GitObjectId id, String delta) {
    String link = test_offset_link(pack->bytes.size - pack->offsets[base_entry_index]);
    return test_pack_add_stream(pack, id, TEST_PACK_TYPE_OFFSET_DELTA, delta.size, link, test_deflate(delta));
}

static uint32_t test_pack_add_reference_delta(TestPack *pack, GitObjectId base_id, GitObjectId id, String delta) {
    return test_pack_add_stream(pack, id, TEST_PACK_TYPE_REFERENCE_DELTA, delta.size, String{base_id.bytes, GIT_SHA1_SIZE},
                                test_deflate(delta));
}

// Writes "<name>.pack" and "<name>.idx" into the pack directory of the repository at `path`. With
// `has_large_offsets` every offset goes through the index file's table of 64-bit offsets.
static void test_pack_write(TestPack *pack, String path, const char *name, bool has_large_offsets) {
    uint64_t arena_mark = test_arena.used_size;
    ASSERT(!pack->bytes.is_truncated);
    uint32_t count = pack->entry_count;
    for (uint32_t byte_index = 0; byte_index < 4; byte_index += 1)
        pack->bytes.data[8 + byte_index] = (uint8_t)(count >> (24 - 8 * byte_index));
    GitObjectId pack_checksum = test_sha1(string_builder_string(&pack->bytes), String{});
    String pack_content = string_builder_string(&pack->bytes);

    uint32_t *sorted_indices = arena_allocate_array<uint32_t>(&test_arena, count);
    for (uint32_t index = 0; index < count; index += 1) sorted_indices[index] = index;
    for (uint32_t index = 1; index < count; index += 1) {
        uint32_t moved = sorted_indices[index];
        uint32_t position = index;
        while (position > 0 &&
               memcmp(pack->ids[sorted_indices[position - 1]].bytes, pack->ids[moved].bytes, GIT_SHA1_SIZE) > 0) {
            sorted_indices[position] = sorted_indices[position - 1];
            position -= 1;
        }
        sorted_indices[position] = moved;
    }
    StringBuilder index = string_builder_create(8 + 1024 + (uint64_t)count * 36 + 40, &test_arena);
    string_builder_append(&index, string_literal("\377tOc"));
    test_big_endian_append(&index, 2, 4);
    uint32_t sorted_position = 0;
    for (uint32_t first_byte = 0; first_byte < 256; first_byte += 1) {
        while (sorted_position < count && pack->ids[sorted_indices[sorted_position]].bytes[0] <= first_byte)
            sorted_position += 1;
        test_big_endian_append(&index, sorted_position, 4);
    }
    for (uint32_t position = 0; position < count; position += 1) {
        string_builder_append(&index, String{pack->ids[sorted_indices[position]].bytes, GIT_SHA1_SIZE});
    }
    for (uint32_t position = 0; position < count; position += 1) {
        uint32_t entry_index = sorted_indices[position];
        uint64_t end_offset = entry_index + 1 < count ? pack->offsets[entry_index + 1] : pack_content.size;
        uint64_t checksum =
            crc32(0, pack_content.data + pack->offsets[entry_index], (uInt)(end_offset - pack->offsets[entry_index]));
        test_big_endian_append(&index, checksum, 4);
    }
    for (uint32_t position = 0; position < count; position += 1) {
        test_big_endian_append(&index, has_large_offsets ? 0x80000000u | position : pack->offsets[sorted_indices[position]],
                               4);
    }
    for (uint32_t position = 0; position < count && has_large_offsets; position += 1) {
        test_big_endian_append(&index, pack->offsets[sorted_indices[position]], 8);
    }
    string_builder_append(&index, String{pack_checksum.bytes, GIT_SHA1_SIZE});
    GitObjectId index_checksum = test_sha1(string_builder_string(&index), String{});
    string_builder_append(&index, String{index_checksum.bytes, GIT_SHA1_SIZE});
    ASSERT(!index.is_truncated);

    char file_name[256];
    snprintf(file_name, sizeof(file_name), ".git/objects/pack/%s.pack", name);
    String pack_path = test_git_path(&test_arena, path, file_name);
    StringBuilder whole_pack = string_builder_create(pack_content.size + GIT_SHA1_SIZE, &test_arena);
    string_builder_append(&whole_pack, pack_content);
    string_builder_append(&whole_pack, String{pack_checksum.bytes, GIT_SHA1_SIZE});
    CHECK(test_file_write(pack_path, string_builder_string(&whole_pack)));
    snprintf(file_name, sizeof(file_name), ".git/objects/pack/%s.idx", name);
    CHECK(test_file_write(test_git_path(&test_arena, path, file_name), string_builder_string(&index)));
    arena_rewind(&test_arena, arena_mark);
}

// Reads one object and compares it with what it must be.
static bool test_object_is(GitRepository *repository, GitObjectId id, GitObjectKind expected_kind, String expected_content) {
    uint64_t arena_mark = test_arena.used_size;
    GitObjectKind kind = GitObjectKind::None;
    uint64_t size = 0;
    String content = {};
    bool is_equal = git_object_read_header(repository, id, &kind, &size) == GitResult::Ok && kind == expected_kind &&
                    size == expected_content.size;
    is_equal = is_equal &&
               git_object_read(repository, id, UINT64_MAX, &test_arena, &kind, &content, nullptr) == GitResult::Ok &&
               kind == expected_kind && string_equals(content, expected_content) && repository->scratch.used_size == 0;
    arena_rewind(&test_arena, arena_mark);
    return is_equal;
}

static GitResult test_object_read_result(GitRepository *repository, GitObjectId id) {
    uint64_t arena_mark = test_arena.used_size;
    GitObjectKind kind = GitObjectKind::Blob;
    String content = string_literal("untouched");
    GitResult result = git_object_read(repository, id, UINT64_MAX, &test_arena, &kind, &content, nullptr);
    CHECK(result == GitResult::Ok || (kind == GitObjectKind::None && content.data == nullptr && content.size == 0));
    CHECK(result == GitResult::Ok || test_arena.used_size == arena_mark);
    CHECK(repository->scratch.used_size == 0);
    arena_rewind(&test_arena, arena_mark);
    return result;
}

static String test_text_create(uint64_t seed, uint64_t size) {
    uint8_t *bytes = arena_allocate(&test_arena, size, 1);
    uint64_t random_state = seed;
    for (uint64_t offset = 0; offset < size; offset += 1) {
        uint64_t value = random_next(&random_state);
        bytes[offset] = value % 13 == 0 ? '\n' : (uint8_t)('a' + value % 26);
    }
    return String{bytes, size};
}

// Deltas whose base lies outside their pack: loose, in a pack the git program wrote, in another
// handmade pack. The git program does not read such packs, so the contents are their own oracle.
static void test_delta_base_elsewhere() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "thin");
    test_git_run(&test_arena, test_root, "git init -q -b main thin");
    String loose_base = test_text_create(1, 5000);
    String packed_base = test_text_create(2, 70000);
    String handmade_base = test_text_create(3, 300);
    CHECK(test_file_write(test_git_path(&test_arena, path, "loose-base"), loose_base));
    CHECK(test_file_write(test_git_path(&test_arena, path, "packed-base"), packed_base));
    test_git_run(
        &test_arena, path,
        "git add packed-base && git commit -q -m base && git repack -q -d && git hash-object -w loose-base >/dev/null");
    GitObjectId loose_base_id = test_object_id("blob", loose_base);
    GitObjectId packed_base_id = test_object_id("blob", packed_base);

    // Each chain: a reference delta on the outside base, a reference delta on that, an offset delta on that.
    String bases[3] = {loose_base, packed_base, handmade_base};
    GitObjectId base_ids[3] = {loose_base_id, packed_base_id, test_object_id("blob", handmade_base)};
    String contents[3][3];
    GitObjectId ids[3][3];
    TestPack *base_pack = test_pack_create(1 << 16);
    test_pack_add_object(base_pack, "blob", handmade_base);
    test_pack_write(base_pack, path, "pack-handmade-base", true);
    TestPack *pack = test_pack_create(1 << 20);
    for (uint32_t chain_index = 0; chain_index < 3; chain_index += 1) {
        String previous = bases[chain_index];
        GitObjectId previous_id = base_ids[chain_index];
        uint32_t previous_entry_index = 0;
        for (uint32_t link_index = 0; link_index < 3; link_index += 1) {
            StringBuilder content = string_builder_create(previous.size + 40000, &test_arena);
            string_builder_append(&content, string_slice(previous, 0, previous.size - previous.size / 4));
            string_builder_append(&content,
                                  test_text_create(10 + chain_index * 3 + link_index, link_index == 1 ? 30000 : 50));
            contents[chain_index][link_index] = string_builder_string(&content);
            ids[chain_index][link_index] = test_object_id("blob", contents[chain_index][link_index]);
            String delta = test_delta_create(previous, contents[chain_index][link_index]);
            if (link_index < 2) {
                previous_entry_index = test_pack_add_reference_delta(pack, previous_id, ids[chain_index][link_index], delta);
            } else {
                test_pack_add_offset_delta(pack, previous_entry_index, ids[chain_index][link_index], delta);
            }
            previous = contents[chain_index][link_index];
            previous_id = ids[chain_index][link_index];
        }
    }
    test_pack_write(pack, path, "pack-handmade-thin", false);

    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        for (uint32_t chain_index = 0; chain_index < 3; chain_index += 1) {
            for (uint32_t link = 3; link-- > 0;) {
                CHECK(test_object_is(&repository, ids[chain_index][link], GitObjectKind::Blob, contents[chain_index][link]));
            }
            CHECK(test_object_is(&repository, base_ids[chain_index], GitObjectKind::Blob, bases[chain_index]));
        }
    }
    // Without its base a delta names an object the repository does not hold.
    uint8_t loose_base_digits[2 * GIT_SHA1_SIZE + 1] = {};
    git_object_id_format(loose_base_id, GIT_SHA1_SIZE, loose_base_digits);
    test_git_run(&test_arena, path, "rm .git/objects/%.2s/%s", (const char *)loose_base_digits,
                 (const char *)loose_base_digits + 2);
    repository.delta_cache_entry_count = 0;
    arena_rewind(&repository.delta_cache_arena, 0);
    CHECK(test_object_read_result(&repository, ids[0][2]) == GitResult::ObjectMissing);
    CHECK(test_object_read_result(&repository, ids[0][0]) == GitResult::ObjectMissing);
    GitObjectKind kind;
    uint64_t size;
    CHECK(git_object_read_header(&repository, ids[0][2], &kind, &size) == GitResult::ObjectMissing);
    CHECK(test_object_is(&repository, ids[1][2], GitObjectKind::Blob, contents[1][2]));
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// What a reader must refuse without harm: every entry of these packs breaks the format in one way.
static void test_hostile_packs() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "hostile");
    test_git_run(&test_arena, test_root, "git init -q -b main hostile");
    String base = test_text_create(7, 2000);
    String other = test_text_create(8, 2000);
    GitObjectId base_id = test_object_id("blob", base);
    TestPack *pack = test_pack_create(8 << 20);
    uint32_t base_entry = test_pack_add_object(pack, "blob", base);
    String deflated = test_deflate(base);
    uint8_t garbage_bytes[64];
    memset(garbage_bytes, 0xA5, sizeof(garbage_bytes));
    String garbage = {garbage_bytes, sizeof(garbage_bytes)};
    uint32_t number = 0;
    GitObjectId corrupt_ids[64];
    uint32_t corrupt_count = 0;

    // Sizes that do not match the stream, streams that are not streams, kinds that do not exist.
    corrupt_ids[corrupt_count++] =
        pack->ids[test_pack_add_stream(pack, test_fake_id(number++), 3, base.size + 1, String{}, deflated)];
    corrupt_ids[corrupt_count++] =
        pack->ids[test_pack_add_stream(pack, test_fake_id(number++), 3, base.size - 1, String{}, deflated)];
    corrupt_ids[corrupt_count++] =
        pack->ids[test_pack_add_stream(pack, test_fake_id(number++), 3, 1ull << 62, String{}, deflated)];
    corrupt_ids[corrupt_count++] =
        pack->ids[test_pack_add_stream(pack, test_fake_id(number++), 3, UINT64_MAX, String{}, deflated)];
    corrupt_ids[corrupt_count++] = pack->ids[test_pack_add_stream(pack, test_fake_id(number++), 3, 64, String{}, garbage)];
    corrupt_ids[corrupt_count++] = pack->ids[test_pack_add_stream(pack, test_fake_id(number++), 3, base.size, String{},
                                                                  string_slice(deflated, 0, deflated.size / 2))];
    corrupt_ids[corrupt_count++] =
        pack->ids[test_pack_add_stream(pack, test_fake_id(number++), 0, base.size, String{}, deflated)];
    corrupt_ids[corrupt_count++] =
        pack->ids[test_pack_add_stream(pack, test_fake_id(number++), 5, base.size, String{}, deflated)];
    // The content is sound but is not what the object id says.
    corrupt_ids[corrupt_count++] =
        pack->ids[test_pack_add_stream(pack, test_object_id("blob", garbage), 3, base.size, String{}, deflated)];
    corrupt_ids[corrupt_count++] =
        pack->ids[test_pack_add_stream(pack, test_object_id("tree", base), 4, base.size, String{}, deflated)];

    // Deltas: a base before the pack, the entry itself as its base, instructions that reach outside
    // the base, the delta or the result, sizes that disagree, the reserved instruction.
    String sound_delta = test_delta_create(base, other);
    String deflated_delta = test_deflate(sound_delta);
    uint8_t far_link[] = {0xff, 0xff, 0xff, 0x7f};
    uint8_t zero_link[] = {0x00};
    uint8_t endless_link[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    corrupt_ids[corrupt_count++] = pack->ids[test_pack_add_stream(pack, test_fake_id(number++), 6, sound_delta.size,
                                                                  String{far_link, sizeof(far_link)}, deflated_delta)];
    corrupt_ids[corrupt_count++] = pack->ids[test_pack_add_stream(pack, test_fake_id(number++), 6, sound_delta.size,
                                                                  String{zero_link, sizeof(zero_link)}, deflated_delta)];
    corrupt_ids[corrupt_count++] = pack->ids[test_pack_add_stream(
        pack, test_fake_id(number++), 6, sound_delta.size, String{endless_link, sizeof(endless_link)}, deflated_delta)];
    const uint8_t base_size_low = (uint8_t)(0x80 | (base.size & 0x7f));
    const uint8_t base_size_high = (uint8_t)(base.size >> 7);
    uint8_t copy_past_base[] = {base_size_low, base_size_high, 10, 0x91, 0xcc, 10, 10};
    uint8_t copy_past_base_offset[] = {base_size_low, base_size_high, 10, 0x9f, 0xff, 0xff, 0xff, 0xff, 10};
    uint8_t copy_past_result[] = {base_size_low, base_size_high, 10, 0x90, 11};
    uint8_t insert_past_delta[] = {base_size_low, base_size_high, 10, 10, 'a', 'b'};
    uint8_t insert_past_result[] = {base_size_low, base_size_high, 2, 3, 'a', 'b', 'c'};
    uint8_t short_result[] = {base_size_low, base_size_high, 10, 3, 'a', 'b', 'c'};
    uint8_t reserved_instruction[] = {base_size_low, base_size_high, 3, 0, 'a', 'b', 'c'};
    uint8_t wrong_base_size[] = {5, 3, 3, 'a', 'b', 'c'};
    uint8_t cut_copy[] = {base_size_low, base_size_high, 10, 0x91};
    uint8_t endless_size[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 3, 3, 'a', 'b', 'c'};
    uint8_t huge_result[] = {base_size_low, base_size_high, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                             0xff,          0xff,           0x7f, 3,    'a',  'b',  'c'};
    uint8_t only_header[] = {base_size_low};
    String bad_deltas[] = {
        {copy_past_base, sizeof(copy_past_base)},
        {copy_past_base_offset, sizeof(copy_past_base_offset)},
        {copy_past_result, sizeof(copy_past_result)},
        {insert_past_delta, sizeof(insert_past_delta)},
        {insert_past_result, sizeof(insert_past_result)},
        {short_result, sizeof(short_result)},
        {reserved_instruction, sizeof(reserved_instruction)},
        {wrong_base_size, sizeof(wrong_base_size)},
        {cut_copy, sizeof(cut_copy)},
        {endless_size, sizeof(endless_size)},
        {huge_result, sizeof(huge_result)},
        {only_header, sizeof(only_header)},
        {nullptr, 0},
    };
    for (uint32_t delta_index = 0; delta_index < sizeof(bad_deltas) / sizeof(bad_deltas[0]); delta_index += 1) {
        corrupt_ids[corrupt_count++] =
            pack->ids[test_pack_add_offset_delta(pack, base_entry, test_fake_id(number++), bad_deltas[delta_index])];
        corrupt_ids[corrupt_count++] =
            pack->ids[test_pack_add_reference_delta(pack, base_id, test_fake_id(number++), bad_deltas[delta_index])];
    }
    // A sound delta comes last: the entries before it do no harm to it.
    GitObjectId other_id = test_object_id("blob", other);
    test_pack_add_offset_delta(pack, base_entry, other_id, sound_delta);
    // An entry whose header runs into the end of the pack.
    GitObjectId cut_id = test_fake_id(number++);
    uint8_t cut_header[] = {0xb0, 0x80, 0x80};
    pack->ids[pack->entry_count] = cut_id;
    pack->offsets[pack->entry_count] = pack->bytes.size;
    pack->entry_count += 1;
    string_builder_append(&pack->bytes, String{cut_header, sizeof(cut_header)});
    test_pack_write(pack, path, "pack-hostile", false);

    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        CHECK(test_object_is(&repository, base_id, GitObjectKind::Blob, base));
        CHECK(test_object_is(&repository, other_id, GitObjectKind::Blob, other));
        for (uint32_t corrupt_index = 0; corrupt_index < corrupt_count; corrupt_index += 1) {
            GitResult result = test_object_read_result(&repository, corrupt_ids[corrupt_index]);
            CHECK(result == GitResult::Corrupt || result == GitResult::TooLarge);
            if (result != GitResult::Corrupt && result != GitResult::TooLarge)
                printf("  hostile entry %u: result %u\n", corrupt_index, (uint32_t)result);
            GitObjectKind kind;
            uint64_t size;
            GitResult header_result = git_object_read_header(&repository, corrupt_ids[corrupt_index], &kind, &size);
            CHECK(header_result == GitResult::Ok || header_result == GitResult::Corrupt);
            CHECK(repository.scratch.used_size == 0);
        }
        CHECK(test_object_read_result(&repository, cut_id) == GitResult::Corrupt);
    }
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// A pack entry whose header gives another kind than the object has: a blob and a tag passed off as
// commits. git_object_read_header believes the entry; nothing that names a commit does.
static void test_mistyped_pack_entries() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "mistyped");
    test_git_run(&test_arena, test_root, "git init -q -b main mistyped");
    test_git_run(&test_arena, path,
                 "echo content > file && git add file && git commit -q -m commit && git tag -a -m tag tagged");
    GitObjectId commit_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD");
    String blob = string_literal(
        "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904\ncommitter C <c@example.com> 5 +0000\n\nnot a commit\n");
    GitObjectId blob_id = test_object_id("blob", blob);
    char tag_text[256];
    uint8_t digits[2 * GIT_SHA1_SIZE + 1] = {};
    git_object_id_format(commit_id, GIT_SHA1_SIZE, digits);
    snprintf(tag_text, sizeof(tag_text),
             "object %s\ntype commit\ntag mistyped\ntagger C <c@example.com> 5 +0000\n\nmessage\n", (const char *)digits);
    String tag = string_from_c_string(tag_text);
    GitObjectId tag_id = test_object_id("tag", tag);
    TestPack *pack = test_pack_create(1 << 16);
    test_pack_add_stream(pack, blob_id, 1, blob.size, String{}, test_deflate(blob));
    test_pack_add_stream(pack, tag_id, 1, tag.size, String{}, test_deflate(tag));
    test_pack_write(pack, path, "pack-mistyped", false);
    git_object_id_format(blob_id, GIT_SHA1_SIZE, digits);
    CHECK(test_file_write(test_git_path(&test_arena, path, ".git/refs/heads/blob"),
                          string_from_c_string((const char *)digits)));
    git_object_id_format(tag_id, GIT_SHA1_SIZE, digits);
    CHECK(test_file_write(test_git_path(&test_arena, path, ".git/refs/tags/mistyped"),
                          string_from_c_string((const char *)digits)));

    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitObjectKind kind;
    uint64_t size;
    CHECK(git_object_read_header(&repository, blob_id, &kind, &size) == GitResult::Ok && kind == GitObjectKind::Commit);
    GitObjectId peeled_id;
    CHECK(test_object_read_result(&repository, blob_id) == GitResult::Corrupt);
    CHECK(test_object_read_result(&repository, tag_id) == GitResult::Corrupt);
    CHECK(git_object_peel_to_commit(&repository, blob_id, &peeled_id) == GitResult::Corrupt &&
          git_object_id_is_zero(peeled_id));
    CHECK(git_object_peel_to_commit(&repository, tag_id, &peeled_id) == GitResult::Corrupt &&
          git_object_id_is_zero(peeled_id));
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("blob"), &peeled_id) == GitResult::Corrupt);
    CHECK(git_ref_read(&repository, GitRefKind::Tag, string_literal("mistyped"), &peeled_id) == GitResult::Corrupt);
    CHECK(git_ref_read(&repository, GitRefKind::Tag, string_literal("tagged"), &peeled_id) == GitResult::Ok);
    CHECK(git_object_id_equals(peeled_id, commit_id));
    GitCommit commit;
    CHECK(git_commit_read(&repository, blob_id, &test_arena, &commit) == GitResult::Corrupt);
    CHECK(git_merge_base(&repository, blob_id, commit_id, 100, &peeled_id, nullptr) == GitResult::Corrupt);
    GitRef *refs = nullptr;
    uint32_t ref_count = 0;
    CHECK(git_refs_list(&repository, &test_arena, &refs, &ref_count, nullptr) == GitResult::Ok && ref_count == 2);
    CHECK(ref_count == 2 && string_equals(refs[0].name, string_literal("main")) &&
          string_equals(refs[1].name, string_literal("tagged")));
    CHECK(repository.scratch.used_size == 0);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// Reference deltas in a circle: one that names itself, two that name each other, and a ring of a
// thousand, in one pack and across two. Each read ends at the chain limit.
static void test_delta_circles() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "circles");
    test_git_run(&test_arena, test_root, "git init -q -b main circles");
    constexpr uint32_t RING_SIZE = 1000;
    String base = test_text_create(9, 500);
    String delta = test_delta_create(base, base);
    TestPack *pack = test_pack_create(1 << 20);
    TestPack *other_pack = test_pack_create(1 << 20);
    test_pack_add_object(pack, "blob", base);
    test_pack_add_object(other_pack, "blob", test_text_create(10, 500));
    test_pack_add_reference_delta(pack, test_fake_id(0), test_fake_id(0), delta);
    test_pack_add_reference_delta(pack, test_fake_id(2), test_fake_id(1), delta);
    test_pack_add_reference_delta(pack, test_fake_id(1), test_fake_id(2), delta);
    for (uint32_t ring_index = 0; ring_index < RING_SIZE; ring_index += 1) {
        test_pack_add_reference_delta(ring_index % 2 == 0 ? pack : other_pack,
                                      test_fake_id(100 + (ring_index + 1) % RING_SIZE), test_fake_id(100 + ring_index),
                                      delta);
    }
    test_pack_write(pack, path, "pack-circles", false);
    test_pack_write(other_pack, path, "pack-circles-other", false);
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(test_object_is(&repository, test_object_id("blob", base), GitObjectKind::Blob, base));
    uint32_t numbers[] = {0, 1, 2, 100, 101, 100 + RING_SIZE - 1};
    uint64_t start = time_now_nanoseconds();
    for (uint32_t index = 0; index < sizeof(numbers) / sizeof(numbers[0]); index += 1) {
        CHECK(test_object_read_result(&repository, test_fake_id(numbers[index])) == GitResult::Corrupt);
        GitObjectKind kind;
        uint64_t size;
        CHECK(git_object_read_header(&repository, test_fake_id(numbers[index]), &kind, &size) == GitResult::Corrupt);
        CHECK(repository.scratch.used_size == 0);
    }
    test_git_print_time("six objects on circles of reference deltas", time_now_nanoseconds() - start);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_delta_chain_limit() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "chain");
    test_git_run(&test_arena, test_root, "git init -q -b main chain");
    // Entry n is the base with n more bytes, stored as a delta against entry n - 1.
    uint32_t link_count = GIT_DELTA_CHAIN_LIMIT + 3;
    String whole = test_text_create(11, 3000 + link_count);
    TestPack *pack = test_pack_create(4 << 20);
    uint32_t previous_entry = test_pack_add_object(pack, "blob", string_slice(whole, 0, 3000));
    for (uint32_t link_index = 1; link_index <= link_count; link_index += 1) {
        String content = string_slice(whole, 0, 3000 + link_index);
        uint8_t delta_bytes[16];
        StringBuilder delta = {delta_bytes, 0, sizeof(delta_bytes), false};
        test_delta_size_append(&delta, content.size - 1);
        test_delta_size_append(&delta, content.size);
        string_builder_append_byte(&delta, 0xb0);
        string_builder_append_byte(&delta, (uint8_t)(content.size - 1));
        string_builder_append_byte(&delta, (uint8_t)((content.size - 1) >> 8));
        string_builder_append_byte(&delta, 1);
        string_builder_append_byte(&delta, content.data[content.size - 1]);
        previous_entry =
            test_pack_add_offset_delta(pack, previous_entry, test_object_id("blob", content), string_builder_string(&delta));
    }
    test_pack_write(pack, path, "pack-chain", false);

    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitObjectKind kind;
    uint64_t size;
    // The longest chain first, with nothing in the cache of delta bases.
    uint64_t start = time_now_nanoseconds();
    CHECK(test_object_read_result(&repository, pack->ids[GIT_DELTA_CHAIN_LIMIT + 1]) == GitResult::Corrupt);
    CHECK(git_object_read_header(&repository, pack->ids[GIT_DELTA_CHAIN_LIMIT + 1], &kind, &size) == GitResult::Corrupt);
    CHECK(test_object_is(&repository, pack->ids[GIT_DELTA_CHAIN_LIMIT], GitObjectKind::Blob,
                         string_slice(whole, 0, 3000 + GIT_DELTA_CHAIN_LIMIT)));
    test_git_print_time("object at the end of a chain of 4096 deltas", time_now_nanoseconds() - start);
    // With bases in the cache the chains are short, and the object beyond the limit is within reach.
    for (uint32_t entry_index = 0; entry_index <= link_count; entry_index += 97) {
        CHECK(test_object_is(&repository, pack->ids[entry_index], GitObjectKind::Blob,
                             string_slice(whole, 0, 3000 + entry_index)));
    }
    CHECK(test_object_is(&repository, pack->ids[link_count], GitObjectKind::Blob, whole));
    CHECK(repository.scratch.used_size == 0);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// Overwrites bytes of a file below the repository's pack directory.
static void test_pack_file_patch(String path, const char *file_name, uint64_t offset, String bytes) {
    uint64_t arena_mark = test_arena.used_size;
    char relative_name[256];
    snprintf(relative_name, sizeof(relative_name), ".git/objects/pack/%s", file_name);
    String file_path = test_git_path(&test_arena, path, relative_name);
    String content;
    test_file_read(file_path, &test_arena, &content);
    ASSERT(content.data != nullptr && offset <= content.size && bytes.size <= content.size - offset);
    memcpy((uint8_t *)content.data + offset, bytes.data, bytes.size);
    CHECK(test_file_write(file_path, content));
    arena_rewind(&test_arena, arena_mark);
}

struct TestPackDamage {
    const char *file_name;
    uint64_t offset;
    String bytes;
    GitResult result;
    const char *reason;
};

// Packs and index files that are unusable as a whole. An object that only such a pack could hold
// is reported with what is wrong with the pack; an object that is elsewhere is still found.
static void test_unusable_packs() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "unusable");
    test_git_run(&test_arena, test_root, "git init -q -b main unusable");
    String packed = test_text_create(21, 900);
    String loose = test_text_create(22, 900);
    CHECK(test_file_write(test_git_path(&test_arena, path, "loose-file"), loose));
    test_git_run(&test_arena, path, "git hash-object -w loose-file >/dev/null");
    GitObjectId packed_id = test_object_id("blob", packed);
    GitObjectId loose_id = test_object_id("blob", loose);
    GitObjectId absent_id = test_fake_id(1);
    uint8_t zeros[8] = {};
    uint8_t ones[8] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    uint8_t three[4] = {0, 0, 0, 3};
    uint8_t four[4] = {0, 0, 0, 4};
    uint8_t large_offsets[8] = {0x80, 0, 0, 9, 0x80, 0, 0, 0};
    uint64_t offsets_offset = 8 + 1024 + 2 * 20 + 2 * 4;
    TestPackDamage damages[] = {
        {"pack-u.idx", 0, {zeros, 4}, GitResult::UnsupportedFormat, "pack index version 1"},
        {"pack-u.idx", 4, {three, 4}, GitResult::UnsupportedFormat, "pack index of an unknown version"},
        {"pack-u.idx", 8 + 4 * 10, {ones, 4}, GitResult::Corrupt, ""},
        {"pack-u.idx", 8 + 4 * 255, {three, 4}, GitResult::Corrupt, ""},
        {"pack-u.idx", 8 + 4 * 255, {ones, 4}, GitResult::Corrupt, ""},
        {"pack-u.idx", offsets_offset, {ones, 8}, GitResult::Corrupt, ""},
        {"pack-u.idx", offsets_offset, {zeros, 8}, GitResult::Corrupt, ""},
        {"pack-u.idx", offsets_offset, {large_offsets, 8}, GitResult::Corrupt, ""},
        {"pack-u.idx", offsets_offset + 2 * 4, {ones, 4}, GitResult::Corrupt, ""},
        {"pack-u.pack", 0, {zeros, 4}, GitResult::Corrupt, ""},
        {"pack-u.pack", 4, {four, 4}, GitResult::UnsupportedFormat, "pack of an unknown version"},
        {"pack-u.pack", 4, {zeros, 4}, GitResult::UnsupportedFormat, "pack of an unknown version"},
        {"pack-u.pack", 8, {three, 4}, GitResult::Corrupt, ""},
    };
    for (uint32_t damage_index = 0; damage_index < sizeof(damages) / sizeof(damages[0]); damage_index += 1) {
        const TestPackDamage *damage = &damages[damage_index];
        uint64_t round_mark = test_arena.used_size;
        TestPack *pack = test_pack_create(1 << 16);
        test_pack_add_object(pack, "blob", packed);
        test_pack_add_object(pack, "blob", string_literal("a second object"));
        test_pack_write(pack, path, "pack-u", false);
        GitRepository repository;
        CHECK(git_repository_open(&repository, path) == GitResult::Ok);
        CHECK(test_object_is(&repository, packed_id, GitObjectKind::Blob, packed));
        git_repository_close(&repository);

        test_pack_file_patch(path, damage->file_name, damage->offset, damage->bytes);
        CHECK(git_repository_open(&repository, path) == GitResult::Ok);
        GitResult result = test_object_read_result(&repository, packed_id);
        CHECK(result == damage->result);
        CHECK(string_equals(repository.unsupported_reason, string_from_c_string(damage->reason)));
        if (result != damage->result) printf("  unusable pack %u: result %u\n", damage_index, (uint32_t)result);
        CHECK(test_object_is(&repository, loose_id, GitObjectKind::Blob, loose));
        GitResult absent_result = test_object_read_result(&repository, absent_id);
        CHECK(absent_result == damage->result || absent_result == GitResult::ObjectMissing);
        CHECK(repository.open_pack_count <= 1);
        git_repository_close(&repository);
        arena_rewind(&test_arena, round_mark);
    }

    // An index file whose offsets all go through its table of 64-bit offsets, with one that names a
    // place far behind the end of the pack.
    TestPack *pack = test_pack_create(1 << 16);
    test_pack_add_object(pack, "blob", packed);
    test_pack_write(pack, path, "pack-u", true);
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(test_object_is(&repository, packed_id, GitObjectKind::Blob, packed));
    git_repository_close(&repository);
    test_pack_file_patch(path, "pack-u.idx", 8 + 1024 + 20 + 4 + 4, String{ones, 8});
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(test_object_read_result(&repository, packed_id) == GitResult::Corrupt);
    git_repository_close(&repository);

    // Files cut short, a pack without its index file and an index file without its pack.
    const char *commands[] = {"cd .git/objects/pack && head -c 1000 pack-u.idx > cut && mv cut pack-u.idx",
                              "cd .git/objects/pack && head -c 40 pack-u.pack > cut && mv cut pack-u.pack",
                              "cd .git/objects/pack && head -c 20 pack-u.pack > cut && mv cut pack-u.pack",
                              "cd .git/objects/pack && : > pack-u.pack",
                              "cd .git/objects/pack && : > pack-u.idx",
                              "rm .git/objects/pack/pack-u.pack",
                              "rm .git/objects/pack/pack-u.idx",
                              "cd .git/objects/pack && rm pack-u.pack && mkdir pack-u.pack"};
    for (uint32_t command_index = 0; command_index < sizeof(commands) / sizeof(commands[0]); command_index += 1) {
        test_git_run(&test_arena, path, "rm -rf .git/objects/pack/*");
        test_pack_write(pack, path, "pack-u", false);
        test_git_run(&test_arena, path, "%s", commands[command_index]);
        CHECK(git_repository_open(&repository, path) == GitResult::Ok);
        GitResult result = test_object_read_result(&repository, packed_id);
        CHECK(result == GitResult::Corrupt || result == GitResult::ObjectMissing);
        CHECK(test_object_is(&repository, loose_id, GitObjectKind::Blob, loose));
        git_repository_close(&repository);
    }
    arena_rewind(&test_arena, arena_mark);
}

// Damages "<name>.pack" in the file itself, which a repository that holds it open sees, and then
// puts a sound copy under its name as a new file, which that repository does not see.
static void test_pack_damage_and_replace(String path, const char *name, uint64_t offset, String bytes) {
    uint64_t arena_mark = test_arena.used_size;
    char file_name[256];
    snprintf(file_name, sizeof(file_name), ".git/objects/pack/%s.pack", name);
    String file_path = test_git_path(&test_arena, path, file_name);
    String sound;
    test_file_read(file_path, &test_arena, &sound);
    ASSERT(sound.data != nullptr);
    snprintf(file_name, sizeof(file_name), "%s.pack", name);
    test_pack_file_patch(path, file_name, offset, bytes);
    snprintf(file_name, sizeof(file_name), ".git/objects/pack/%s.pack.new", name);
    String new_path = test_git_path(&test_arena, path, file_name);
    CHECK(test_file_write(new_path, sound));
    CHECK(rename(string_to_c_string(new_path, &test_arena), string_to_c_string(file_path, &test_arena)) == 0);
    arena_rewind(&test_arena, arena_mark);
}

// A file system with a coarse clock, played by setting the time of the pack directory by hand: a
// pack that arrives in the step of the clock in which the directory was listed leaves the time of
// the directory as it was, and its objects are found all the same.
static void test_coarse_pack_directory_time() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_copy("packed", "coarse");
    String pack_directory_path = test_git_path(&test_arena, path, ".git/objects/pack");
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitObjectKind kind;
    uint64_t size;
    bool is_listed_in_step = false;
    struct timeval times[2] = {};
    for (uint32_t attempt = 0; attempt < 5 && !is_listed_in_step; attempt += 1) {
        // The directory changed in this second, and the reader lists it in the same second or the next.
        uint64_t start = time_now_nanoseconds();
        times[0].tv_sec = time(nullptr);
        times[1].tv_sec = times[0].tv_sec;
        CHECK(utimes((const char *)pack_directory_path.data, times) == 0);
        CHECK(git_object_read_header(&repository, test_fake_id(77), &kind, &size) == GitResult::ObjectMissing);
        is_listed_in_step = time_now_nanoseconds() - start < 1000000000;
    }
    CHECK(is_listed_in_step);
    test_git_run(&test_arena, path,
                 "echo coarse > coarse.txt && git add coarse.txt && git commit -q -m coarse && git repack -q -d");
    CHECK(utimes((const char *)pack_directory_path.data, times) == 0);
    GitObjectId blob_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD:coarse.txt");
    uint8_t digits[2 * GIT_SHA1_SIZE + 1] = {};
    git_object_id_format(blob_id, GIT_SHA1_SIZE, digits);
    CHECK(test_git_status(&test_arena, path, "test ! -e .git/objects/%.2s/%s", (const char *)digits,
                          (const char *)digits + 2) == 0);
    CHECK(test_object_is(&repository, blob_id, GitObjectKind::Blob, string_literal("coarse\n")));

    // A directory that was listed long after its last change is not listed for every object that is absent.
    times[0].tv_sec -= 3600;
    times[1].tv_sec = times[0].tv_sec;
    CHECK(utimes((const char *)pack_directory_path.data, times) == 0);
    CHECK(git_object_read_header(&repository, test_fake_id(77), &kind, &size) == GitResult::ObjectMissing);
    uint64_t system_call_count = git_system_call_count.load();
    for (uint32_t index = 0; index < 100; index += 1) {
        CHECK(git_object_read_header(&repository, test_fake_id(100 + index), &kind, &size) == GitResult::ObjectMissing);
    }
    CHECK(git_system_call_count.load() - system_call_count < 100 * 8);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// A pack the repository holds open is damaged and then put back as a new file: the file that is
// open stays damaged. The read that meets the damage reads again from the file that is there now.
static void test_stale_open_packs() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "stale");
    test_git_run(&test_arena, test_root, "git init -q -b main stale");
    String base = test_text_create(41, 3000);
    String plain = test_text_create(42, 3000);
    String changed = test_text_create(41, 3200);
    GitObjectId base_id = test_object_id("blob", base);
    GitObjectId plain_id = test_object_id("blob", plain);
    GitObjectId changed_id = test_object_id("blob", changed);
    TestPack *pack = test_pack_create(1 << 16);
    uint32_t base_entry_index = test_pack_add_object(pack, "blob", base);
    uint32_t plain_entry_index = test_pack_add_object(pack, "blob", plain);
    uint32_t changed_entry_index =
        test_pack_add_offset_delta(pack, base_entry_index, changed_id, test_delta_create(base, changed));
    test_pack_write(pack, path, "pack-s", false);
    uint8_t junk[16];
    memset(junk, 0xa5, sizeof(junk));
    uint8_t unknown_type = 0x50;
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(test_object_is(&repository, base_id, GitObjectKind::Blob, base) && repository.open_pack_count == 1);
    GitObjectKind kind;
    String content;
    uint64_t size = 0;

    // In the stream of an object that is stored whole.
    test_pack_damage_and_replace(path, "pack-s", pack->offsets[plain_entry_index] + 40, String{junk, sizeof(junk)});
    CHECK(git_object_read(&repository, plain_id, UINT64_MAX, &test_arena, &kind, &content, nullptr) == GitResult::Ok);
    CHECK(kind == GitObjectKind::Blob && string_equals(content, plain) && repository.open_pack_count == 1);
    // In the header of an entry, which is all that git_object_read_header reads of it.
    CHECK(test_object_is(&repository, base_id, GitObjectKind::Blob, base) && repository.open_pack_count == 1);
    test_pack_damage_and_replace(path, "pack-s", pack->offsets[changed_entry_index], String{&unknown_type, 1});
    CHECK(git_object_read_header(&repository, changed_id, &kind, &size) == GitResult::Ok);
    CHECK(kind == GitObjectKind::Blob && size == changed.size && repository.open_pack_count == 1);
    // In a delta whose base the delta cache holds.
    CHECK(test_object_is(&repository, changed_id, GitObjectKind::Blob, changed) && repository.delta_cache_entry_count == 1);
    test_pack_damage_and_replace(path, "pack-s", pack->offsets[changed_entry_index] + 8, String{junk, sizeof(junk)});
    CHECK(git_object_read(&repository, changed_id, UINT64_MAX, &test_arena, &kind, &content, nullptr) == GitResult::Ok);
    CHECK(kind == GitObjectKind::Blob && string_equals(content, changed) && repository.scratch.used_size == 0);

    // Damage in the file that has the name: read twice at most, refused, and read again once it is mended.
    String sound;
    test_file_read(test_git_path(&test_arena, path, ".git/objects/pack/pack-s.pack"), &test_arena, &sound);
    test_pack_file_patch(path, "pack-s.pack", pack->offsets[plain_entry_index] + 40, String{junk, sizeof(junk)});
    uint64_t pread_count_before = git_pread_call_count.load();
    CHECK(test_object_read_result(&repository, plain_id) == GitResult::Corrupt && repository.open_pack_count == 0);
    uint64_t first_pread_count = git_pread_call_count.load() - pread_count_before;
    pread_count_before = git_pread_call_count.load();
    CHECK(test_object_read_result(&repository, plain_id) == GitResult::Corrupt && repository.open_pack_count == 0);
    uint64_t second_pread_count = git_pread_call_count.load() - pread_count_before;
    CHECK(second_pread_count > 0 && first_pread_count < 2 * second_pread_count);
    CHECK(git_object_read_header(&repository, plain_id, &kind, &size) == GitResult::Ok && size == plain.size);
    CHECK(test_file_write(test_git_path(&test_arena, path, ".git/objects/pack/pack-s.pack"), sound));
    CHECK(test_object_is(&repository, plain_id, GitObjectKind::Blob, plain));
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// Writes the file of a loose object: `raw` (the header "<kind> <size>", a zero byte, the content)
// deflated, or as it is when `is_deflated` is false, under the name `id`.
static void test_loose_file_write(String path, GitObjectId id, String raw, bool is_deflated) {
    uint64_t arena_mark = test_arena.used_size;
    uint8_t digits[2 * GIT_SHA1_SIZE + 1] = {};
    git_object_id_format(id, GIT_SHA1_SIZE, digits);
    char name[128];
    snprintf(name, sizeof(name), ".git/objects/%.2s", (const char *)digits);
    String directory = test_git_path(&test_arena, path, name);
    mkdir((const char *)directory.data, 0755);
    String file_path = test_git_path(&test_arena, directory, (const char *)digits + 2);
    unlink((const char *)file_path.data);
    CHECK(test_file_write(file_path, is_deflated ? test_deflate(raw) : raw));
    arena_rewind(&test_arena, arena_mark);
}

static GitObjectId test_loose_object_write(String path, const char *kind_name, String content) {
    uint64_t arena_mark = test_arena.used_size;
    GitObjectId id = test_object_id(kind_name, content);
    StringBuilder raw = string_builder_create(content.size + 64, &test_arena);
    string_builder_append(&raw, string_from_c_string(kind_name));
    string_builder_append_byte(&raw, ' ');
    string_builder_append_uint64(&raw, content.size);
    string_builder_append_byte(&raw, 0);
    string_builder_append(&raw, content);
    test_loose_file_write(path, id, string_builder_string(&raw), true);
    arena_rewind(&test_arena, arena_mark);
    return id;
}

static void test_loose_object_shapes() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "loose-shapes");
    test_git_run(&test_arena, test_root, "git init -q -b main loose-shapes");
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);

    // Sound objects of sizes around the block the reader starts with, checked by the git program too.
    uint64_t sizes[] = {0, 1, 31, 32, 33, 4000, 4096, 5000, 70000, 300000};
    for (uint32_t size_index = 0; size_index < sizeof(sizes) / sizeof(sizes[0]); size_index += 1) {
        String content = test_text_create(100 + size_index, sizes[size_index]);
        GitObjectId id = test_loose_object_write(path, "blob", content);
        CHECK(test_object_is(&repository, id, GitObjectKind::Blob, content));
        uint8_t digits[2 * GIT_SHA1_SIZE + 1] = {};
        git_object_id_format(id, GIT_SHA1_SIZE, digits);
        String git_size = test_git_run(&test_arena, path, "git cat-file -s %s", (const char *)digits);
        uint64_t parsed_size = 0;
        CHECK(string_parse_uint64(git_size, &parsed_size) && parsed_size == sizes[size_index]);
    }

    const char *raw_texts[] = {
        "blob 5\0hello world",       // more content than the header says
        "blob 50\0hello",            // less
        "blub 5\0hello",             // no such kind
        "blob 05\0hello",            // a size git does not write
        "blob  5\0hello",            // two spaces
        "blob 5 \0hello",            // a space after the size
        "blob\0hello",               // no size
        "blob 99999999999999999999999\0hello",
        "blob 18446744073709551615\0hello",
        "blob 4611686018427387904\0hello",
        "blob -5\0hello",
        "blob 5",                    // no zero byte
        "",
        "commit 5\0hello",           // sound as an object, but not the one the name says
    };
    uint64_t raw_sizes[] = {17, 13, 12, 13, 13, 13, 10, 34, 31, 30, 13, 6, 0, 14};
    for (uint32_t raw_index = 0; raw_index < sizeof(raw_sizes) / sizeof(raw_sizes[0]); raw_index += 1) {
        GitObjectId id = test_fake_id(raw_index);
        test_loose_file_write(path, id, String{(const uint8_t *)raw_texts[raw_index], raw_sizes[raw_index]}, true);
        GitResult result = test_object_read_result(&repository, id);
        CHECK(result == GitResult::Corrupt);
        if (result != GitResult::Corrupt) printf("  loose shape %u: result %u\n", raw_index, (uint32_t)result);
        GitObjectKind kind;
        uint64_t size;
        GitResult header_result = git_object_read_header(&repository, id, &kind, &size);
        CHECK(header_result == GitResult::Corrupt || raw_index < 2 || raw_index == 13);
    }
    // Not a zlib stream at all, an empty file, a stream cut short, a directory in the file's place.
    String content = test_text_create(200, 50000);
    GitObjectId id = test_loose_object_write(path, "blob", content);
    CHECK(test_object_is(&repository, id, GitObjectKind::Blob, content));
    test_loose_file_write(path, id, string_literal("blob 5\0hello"), false);
    CHECK(test_object_read_result(&repository, id) == GitResult::Corrupt);
    test_loose_file_write(path, id, String{}, false);
    CHECK(test_object_read_result(&repository, id) == GitResult::Corrupt);
    String deflated = test_deflate(content);
    StringBuilder raw = string_builder_create(content.size + 64, &test_arena);
    string_builder_append(&raw, string_literal("blob 50000"));
    string_builder_append_byte(&raw, 0);
    string_builder_append(&raw, content);
    deflated = test_deflate(string_builder_string(&raw));
    for (uint64_t cut_size = 1; cut_size < deflated.size; cut_size += 1 + cut_size / 3) {
        test_loose_file_write(path, id, string_slice(deflated, 0, cut_size), false);
        CHECK(test_object_read_result(&repository, id) == GitResult::Corrupt);
    }
    uint8_t digits[2 * GIT_SHA1_SIZE + 1] = {};
    git_object_id_format(id, GIT_SHA1_SIZE, digits);
    test_git_run(&test_arena, path, "cd .git/objects/%.2s && rm %s && mkdir %s", (const char *)digits,
                 (const char *)digits + 2, (const char *)digits + 2);
    GitResult directory_result = test_object_read_result(&repository, id);
    CHECK(directory_result == GitResult::Corrupt || directory_result == GitResult::ObjectMissing);

    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// A stream that takes megabytes to say nothing: empty stored blocks before the content. The reader
// gives up after reading little more than the content could take.
static void test_padded_loose_stream() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "padded");
    test_git_run(&test_arena, test_root, "git init -q -b main padded");
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    uint64_t empty_block_count = 1 << 20;
    StringBuilder padded = string_builder_create(empty_block_count * 5 + 64, &test_arena);
    string_builder_append(&padded, string_literal("\x78\x01"));
    for (uint64_t block_index = 0; block_index < empty_block_count; block_index += 1) {
        string_builder_append(&padded, String{(const uint8_t *)"\x00\x00\x00\xff\xff", 5});
    }
    String padded_raw = string_literal("blob 5\0hello");
    string_builder_append(&padded, String{(const uint8_t *)"\x01\x0c\x00\xf3\xff", 5});
    string_builder_append(&padded, padded_raw);
    test_big_endian_append(&padded, adler32(adler32(0, nullptr, 0), padded_raw.data, (uInt)padded_raw.size), 4);
    GitObjectId padded_id = test_object_id("blob", string_literal("hello"));
    test_loose_file_write(path, padded_id, string_builder_string(&padded), false);
    uint64_t pread_count_before = git_pread_call_count.load();
    CHECK(test_object_read_result(&repository, padded_id) == GitResult::Corrupt);
    CHECK(git_pread_call_count.load() - pread_count_before <= 4);
    // The same stream without the padding is sound: the stored form is not what was refused.
    StringBuilder stored = string_builder_create(64, &test_arena);
    string_builder_append(&stored, string_literal("\x78\x01"));
    string_builder_append(&stored, String{(const uint8_t *)"\x00\x00\x00\xff\xff\x01\x0c\x00\xf3\xff", 10});
    string_builder_append(&stored, padded_raw);
    test_big_endian_append(&stored, adler32(adler32(0, nullptr, 0), padded_raw.data, (uInt)padded_raw.size), 4);
    test_loose_file_write(path, padded_id, string_builder_string(&stored), false);
    CHECK(test_object_is(&repository, padded_id, GitObjectKind::Blob, string_literal("hello")));
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_limits_and_cancellation() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_copy("packed", "limits");
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    TestGitObject *objects = nullptr;
    uint32_t object_count = 0;
    test_git_objects_read(&test_arena, path, GIT_SHA1_SIZE, &objects, &object_count);
    String loose_content = test_text_create(300, 600000);
    GitObjectId loose_id = test_loose_object_write(path, "blob", loose_content);

    Arena small_arena = arena_create(1 << 14);
    JobControl cancelled_control = {};
    cancelled_control.is_cancel_requested.store(true);
    JobControl idle_control = {};
    uint32_t too_large_count = 0;
    uint32_t arena_full_count = 0;
    uint32_t cancelled_count = 0;
    for (uint32_t object_index = 0; object_index <= object_count; object_index += 1) {
        GitObjectId id = object_index == object_count ? loose_id : objects[object_index].id;
        String expected = object_index == object_count ? loose_content : objects[object_index].content;
        GitObjectKind kind;
        String content;
        // One byte too small a limit refuses the object; the exact size admits it.
        if (expected.size > 0) {
            CHECK(git_object_read(&repository, id, expected.size - 1, &test_arena, &kind, &content, nullptr) ==
                  GitResult::TooLarge);
            CHECK(content.data == nullptr && kind == GitObjectKind::None && repository.scratch.used_size == 0);
            too_large_count += 1;
        }
        uint64_t read_mark = test_arena.used_size;
        CHECK(git_object_read(&repository, id, expected.size, &test_arena, &kind, &content, &idle_control) == GitResult::Ok);
        CHECK(string_equals(content, expected));
        arena_rewind(&test_arena, read_mark);
        CHECK(test_arena.used_size == read_mark);

        arena_rewind(&small_arena, 0);
        uint64_t small_used_size = small_arena.reserved_size - 4000;
        arena_allocate(&small_arena, small_used_size, 1);
        GitResult small_result = git_object_read(&repository, id, UINT64_MAX, &small_arena, &kind, &content, nullptr);
        if (expected.size > 4000) {
            CHECK(small_result == GitResult::ArenaFull && small_arena.used_size == small_used_size &&
                  content.data == nullptr);
            arena_full_count += 1;
        } else {
            CHECK(small_result == GitResult::Ok && string_equals(content, expected));
        }
        GitResult cancelled_result =
            git_object_read(&repository, id, UINT64_MAX, &test_arena, &kind, &content, &cancelled_control);
        CHECK(cancelled_result == GitResult::Cancelled ||
              (cancelled_result == GitResult::Ok && string_equals(content, expected)));
        if (cancelled_result == GitResult::Cancelled) {
            CHECK(content.data == nullptr && test_arena.used_size == read_mark && repository.scratch.used_size == 0);
            cancelled_count += 1;
        }
        arena_rewind(&test_arena, read_mark);
    }
    CHECK(too_large_count > 100 && arena_full_count >= 20 && cancelled_count >= 20);
    printf("  refused: %u too large, %u for a full arena, %u cancelled\n", too_large_count, arena_full_count,
           cancelled_count);
    arena_destroy(&small_arena);
    git_repository_close(&repository);

    CHECK(git_blob_is_lfs_pointer(string_literal("version https://git-lfs.github.com/spec/v1\noid sha256:00\nsize 5\n")));
    CHECK(git_blob_is_lfs_pointer(string_literal("version https://git-lfs.github.com/spec/v1\n")));
    CHECK(!git_blob_is_lfs_pointer(string_literal("version https://git-lfs.github.com/spec/v1")));
    CHECK(!git_blob_is_lfs_pointer(string_literal(" version https://git-lfs.github.com/spec/v1\n")));
    CHECK(!git_blob_is_lfs_pointer(String{}));
    uint8_t *long_pointer = arena_allocate(&test_arena, 1025, 1);
    memset(long_pointer, 'x', 1025);
    memcpy(long_pointer, "version https://git-lfs.github.com/spec/v1\n", 43);
    CHECK(git_blob_is_lfs_pointer(String{long_pointer, 1024}));
    CHECK(!git_blob_is_lfs_pointer(String{long_pointer, 1025}));
    arena_rewind(&test_arena, arena_mark);
}

static void test_tags_and_commits() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_copy("loose", "tags");
    test_git_run(&test_arena, path,
                 "git tag -a -m tree tree-tag 'HEAD^{tree}' && git tag -a -m blob blob-tag HEAD:foo.c && "
                 "i=0; previous=HEAD; while [ $i -le %u ]; do git tag -a -m nested nested-$i $previous; previous=nested-$i; "
                 "i=$((i + 1)); done",
                 GIT_TAG_CHAIN_LIMIT);
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitObjectId head_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD");
    GitObjectId commit_id;
    CHECK(git_object_peel_to_commit(&repository, head_id, &commit_id) == GitResult::Ok &&
          git_object_id_equals(commit_id, head_id));
    CHECK(git_object_peel_to_commit(&repository, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "v1-again"),
                                    &commit_id) == GitResult::Ok);
    CHECK(git_object_id_equals(commit_id, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "v1^{commit}")));
    CHECK(git_object_peel_to_commit(&repository, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "tree-tag"),
                                    &commit_id) == GitResult::NotFound);
    CHECK(git_object_id_is_zero(commit_id));
    CHECK(git_object_peel_to_commit(&repository, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "blob-tag"),
                                    &commit_id) == GitResult::NotFound);
    CHECK(git_object_peel_to_commit(&repository, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD^{tree}"),
                                    &commit_id) == GitResult::NotFound);
    CHECK(git_object_peel_to_commit(&repository, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD:foo.c"),
                                    &commit_id) == GitResult::NotFound);
    CHECK(git_object_peel_to_commit(&repository, test_fake_id(5), &commit_id) == GitResult::ObjectMissing);
    char name[64];
    snprintf(name, sizeof(name), "nested-%u", GIT_TAG_CHAIN_LIMIT - 1);
    CHECK(git_object_peel_to_commit(&repository, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, name), &commit_id) ==
          GitResult::Ok);
    CHECK(git_object_id_equals(commit_id, head_id));
    snprintf(name, sizeof(name), "nested-%u", GIT_TAG_CHAIN_LIMIT);
    CHECK(git_object_peel_to_commit(&repository, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, name), &commit_id) ==
          GitResult::LimitExceeded);
    CHECK(repository.scratch.used_size == 0);
    const char *bad_tags[] = {"",
                              "object",
                              "object 0123\n",
                              "objec 0123456789012345678901234567890123456789\n",
                              "object 0123456789012345678901234567890123456789",
                              "object 012345678901234567890123456789012345678g\n"};
    for (uint32_t index = 0; index < 6; index += 1) {
        GitObjectId tag_id = test_loose_object_write(path, "tag", string_from_c_string(bad_tags[index]));
        CHECK(git_object_peel_to_commit(&repository, tag_id, &commit_id) == GitResult::Corrupt);
    }
    GitObjectId dangling_tag_id = test_loose_object_write(
        path, "tag", string_literal("object 0123456789012345678901234567890123456789\ntype commit\n"));
    CHECK(git_object_peel_to_commit(&repository, dangling_tag_id, &commit_id) == GitResult::ObjectMissing);

    // Commits of every shape: a root, a merge of three, and texts the git program would not write.
    test_git_run(&test_arena, path,
                 "git checkout -q -b one HEAD~2 && echo 1 > one && git add . && git commit -q -m one && "
                 "git checkout -q -b two HEAD~1 && echo 2 > two && git add . && git commit -q -m two && "
                 "git checkout -q main && git merge -q --no-edit -m '  octopus  ' one two");
    GitObjectId merge_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD");
    GitCommit commit;
    CHECK(test_commit_equals_git(&repository, merge_id));
    CHECK(git_commit_read(&repository, merge_id, &test_arena, &commit) == GitResult::Ok && commit.parent_count == 3);
    CHECK(string_equals(commit.summary, string_literal("octopus")));
    GitObjectId root_id = test_git_id(test_git_run(&test_arena, path, "git rev-list --max-parents=0 HEAD"), GIT_SHA1_SIZE);
    CHECK(test_commit_equals_git(&repository, root_id));
    CHECK(git_commit_read(&repository, root_id, &test_arena, &commit) == GitResult::Ok && commit.parent_count == 0);
    CHECK(git_commit_read(&repository, commit.tree_id, &test_arena, &commit) == GitResult::Corrupt);
    CHECK(commit.parent_ids == nullptr && commit.summary.data == nullptr);
    CHECK(git_commit_read(&repository, test_fake_id(6), &test_arena, &commit) == GitResult::ObjectMissing);
    Arena tiny_arena = arena_create(1);
    arena_allocate(&tiny_arena, tiny_arena.reserved_size - 30, 1);
    CHECK(git_commit_read(&repository, merge_id, &tiny_arena, &commit) == GitResult::ArenaFull);
    CHECK(tiny_arena.used_size == tiny_arena.reserved_size - 30 && repository.scratch.used_size == 0);
    arena_destroy(&tiny_arena);

    const char *tree_line = "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904\n";
    const char *parent_line = "parent 0123456789012345678901234567890123456789\n";
    struct TestCommitShape {
        const char *rest;
        bool is_valid;
        uint32_t parent_count;
        int64_t committer_time_seconds;
        const char *summary;
    };
    TestCommitShape shapes[] = {
        {"author A <a@b> 5 +0000\ncommitter C <c@d> 1234567890 +0100\n\nsummary line\n\nbody\n", true, 0, 1234567890,
         "summary line"},
        {"author A <a@b> 5 +0000\ncommitter C <c@d> -86400 +0000\n\n\n\n  later line  \nmore\n", true, 0, -86400,
         "later line"},
        {"committer C <c@d> 99999999999999999999999999 +0000\n\nx", true, 0, INT64_MAX, "x"},
        {"committer no time here\n", true, 0, 0, ""},
        {"author A <a@b> 5 +0000\n", true, 0, 0, ""},
        {"committer C <c> d> 7 +0000\ngpgsig -----BEGIN\n committer C <c@d> 9 +0000\n -----END\n\nsigned\n", true, 0, 7,
         "signed"},
        {"", true, 0, 0, ""},
        {"\n", true, 0, 0, ""},
    };
    for (uint32_t shape_index = 0; shape_index < sizeof(shapes) / sizeof(shapes[0]); shape_index += 1) {
        for (uint32_t parent_count = 0; parent_count < 3; parent_count += 1) {
            StringBuilder text = string_builder_create(1024, &test_arena);
            string_builder_append(&text, string_from_c_string(tree_line));
            for (uint32_t parent_index = 0; parent_index < parent_count; parent_index += 1) {
                string_builder_append(&text, string_from_c_string(parent_line));
            }
            string_builder_append(&text, string_from_c_string(shapes[shape_index].rest));
            GitObjectId id = test_loose_object_write(path, "commit", string_builder_string(&text));
            CHECK(git_commit_read(&repository, id, &test_arena, &commit) == GitResult::Ok);
            CHECK(commit.parent_count == parent_count &&
                  commit.committer_time_seconds == shapes[shape_index].committer_time_seconds);
            CHECK(string_equals(commit.summary, string_from_c_string(shapes[shape_index].summary)));
            CHECK(parent_count == 0 || commit.parent_ids[parent_count - 1].bytes[0] == 0x01);
        }
    }
    const char *bad_commits[] = {
        "",
        "tree",
        "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904",
        "tree 4b825dc642cb6eb9a060e54bf8d69288fbee490\n",
        "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904 \n",
        "parent 0123456789012345678901234567890123456789\n",
        "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904\nparent 0123\n",
        "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904\nparent 0123456789012345678901234567890123456789",
        "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904\nparent 0123456789012345678901234567890123456789x\n",
        "tree 4b825dc642cb6eb9a060e54bf8d69288fbee49zz\n"};
    for (uint32_t index = 0; index < sizeof(bad_commits) / sizeof(bad_commits[0]); index += 1) {
        GitObjectId id = test_loose_object_write(path, "commit", string_from_c_string(bad_commits[index]));
        CHECK(git_commit_read(&repository, id, &test_arena, &commit) == GitResult::Corrupt);
        CHECK(repository.scratch.used_size == 0);
    }
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

struct TestTreeEntry {
    const char *mode;
    const char *name;
    GitObjectId id;
};

static GitObjectId test_tree_write(String path, const TestTreeEntry *entries, uint32_t entry_count) {
    uint64_t arena_mark = test_arena.used_size;
    StringBuilder content = string_builder_create((uint64_t)entry_count * 300 + 16, &test_arena);
    for (uint32_t entry_index = 0; entry_index < entry_count; entry_index += 1) {
        string_builder_append(&content, string_from_c_string(entries[entry_index].mode));
        string_builder_append_byte(&content, ' ');
        string_builder_append(&content, string_from_c_string(entries[entry_index].name));
        string_builder_append_byte(&content, 0);
        string_builder_append(&content, String{entries[entry_index].id.bytes, GIT_SHA1_SIZE});
    }
    ASSERT(!content.is_truncated);
    GitObjectId id = test_loose_object_write(path, "tree", string_builder_string(&content));
    arena_rewind(&test_arena, arena_mark);
    return id;
}

static GitResult test_tree_find_result(GitRepository *repository, GitObjectId tree_id, const char *path,
                                       GitTreeEntry *entry) {
    GitResult result = git_tree_find_path(repository, tree_id, string_from_c_string(path), &test_arena, entry);
    CHECK(repository->scratch.used_size == 0);
    CHECK(result == GitResult::Ok || result == GitResult::InSubmodule || entry->name.data == nullptr);
    return result;
}

static void test_tree_shapes() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "trees");
    test_git_run(&test_arena, test_root, "git init -q -b main trees");
    GitObjectId blob_id = test_loose_object_write(path, "blob", string_literal("content\n"));
    GitObjectId empty_tree_id = test_loose_object_write(path, "tree", String{});
    TestTreeEntry inner_entries[] = {
        {"100644", "README", blob_id}, {"100644", "Readme", blob_id}, {"100644", "x", blob_id}, {"100644", "y", blob_id}};
    GitObjectId inner_id = test_tree_write(path, inner_entries, 4);
    GitObjectId submodule_commit_id = test_fake_id(9);
    TestTreeEntry root_entries[] = {
        {"100644", "a", blob_id},       {"40000", "empty", empty_tree_id},
        {"100644", "foo-bar", blob_id}, {"100644", "foo.c", blob_id},
        {"40000", "foo", inner_id},     {"100644", "foo0", blob_id},
        {"120000", "link", blob_id},    {"100644", "plain", blob_id},
        {"100755", "run", blob_id},     {"160000", "sub", submodule_commit_id},
        {"100644", "sub.x", blob_id},
    };
    GitObjectId root_id = test_tree_write(path, root_entries, 11);
    uint8_t root_digits[2 * GIT_SHA1_SIZE + 1] = {};
    git_object_id_format(root_id, GIT_SHA1_SIZE, root_digits);
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    repository.is_case_insensitive = false;
    CHECK(test_tree_equals_git(&repository, root_id));
    CHECK(test_tree_equals_git(&repository, inner_id));
    CHECK(test_tree_files_equal_git(&repository, (const char *)root_digits));
    GitTreeEntry *entries = nullptr;
    uint32_t entry_count = 0;
    CHECK(git_tree_read(&repository, root_id, &test_arena, &entries, &entry_count) == GitResult::Ok && entry_count == 11);
    CHECK(string_equals(entries[4].name, string_literal("foo")) && entries[4].mode == GIT_MODE_DIRECTORY);
    // A mode only old trees hold is passed on as it is; the git program shows it as 100644.
    TestTreeEntry old_entries[] = {{"100664", "old", blob_id}, {"0100644", "zeros", blob_id}};
    GitObjectId old_id = test_tree_write(path, old_entries, 2);
    GitTreeEntry *old_tree_entries = nullptr;
    CHECK(git_tree_read(&repository, old_id, &test_arena, &old_tree_entries, &entry_count) == GitResult::Ok &&
          entry_count == 2);
    CHECK(old_tree_entries[0].mode == 0100664 &&
          (old_tree_entries[0].mode & GIT_MODE_KIND_MASK) == (GIT_MODE_FILE & GIT_MODE_KIND_MASK));
    CHECK(old_tree_entries[1].mode == GIT_MODE_FILE);
    CHECK(git_tree_read(&repository, empty_tree_id, &test_arena, &entries, &entry_count) == GitResult::Ok &&
          entry_count == 0);
    CHECK(git_tree_read(&repository, blob_id, &test_arena, &entries, &entry_count) == GitResult::Corrupt &&
          entries == nullptr);
    CHECK(git_tree_read(&repository, test_fake_id(3), &test_arena, &entries, &entry_count) == GitResult::ObjectMissing);
    GitTreeFile *files = nullptr;
    uint32_t file_count = 0;
    CHECK(git_tree_list_files(&repository, root_id, &test_arena, &files, &file_count, nullptr) == GitResult::Ok &&
          file_count == 13);
    CHECK(string_equals(files[3].path, string_literal("foo/README")) &&
          string_equals(files[10].path, string_literal("run")));
    CHECK(string_equals(files[11].path, string_literal("sub")) && files[11].mode == GIT_MODE_SUBMODULE);
    CHECK(git_tree_files_find(files, file_count, string_literal("foo/y")) == 6);
    CHECK(git_tree_files_find(files, file_count, string_literal("foo")) == INVALID_INDEX);
    CHECK(git_tree_files_find(files, 0, string_literal("a")) == INVALID_INDEX);
    CHECK(git_tree_list_files(&repository, empty_tree_id, &test_arena, &files, &file_count, nullptr) == GitResult::Ok &&
          file_count == 0);
    CHECK(git_tree_list_files(&repository, blob_id, &test_arena, &files, &file_count, nullptr) == GitResult::Corrupt);

    GitTreeEntry entry;
    CHECK(test_tree_find_result(&repository, root_id, "foo/x", &entry) == GitResult::Ok &&
          string_equals(entry.name, string_literal("x")));
    CHECK(test_tree_find_result(&repository, root_id, "foo", &entry) == GitResult::Ok &&
          git_object_id_equals(entry.id, inner_id));
    CHECK(test_tree_find_result(&repository, root_id, "sub", &entry) == GitResult::Ok && entry.mode == GIT_MODE_SUBMODULE);
    CHECK(test_tree_find_result(&repository, root_id, "sub/inside/file", &entry) == GitResult::InSubmodule);
    CHECK(string_equals(entry.name, string_literal("sub")) && git_object_id_equals(entry.id, submodule_commit_id));
    CHECK(test_tree_find_result(&repository, root_id, "empty", &entry) == GitResult::Ok && entry.mode == GIT_MODE_DIRECTORY);
    const char *absent_paths[] = {"",         "/",       "/a",    "a/", "a/b",        "link/x", "foo//x",  "foo/", "nope",
                                  "foo/nope", "empty/x", "FOO/x", "A",  "foo/readme", "foo/x/", "foo/x/y", ".",    "foo/.."};
    for (uint32_t index = 0; index < sizeof(absent_paths) / sizeof(absent_paths[0]); index += 1) {
        CHECK(test_tree_find_result(&repository, root_id, absent_paths[index], &entry) == GitResult::NotFound);
    }
    CHECK(test_tree_find_result(&repository, test_fake_id(3), "a", &entry) == GitResult::ObjectMissing);
    CHECK(test_tree_find_result(&repository, blob_id, "a", &entry) == GitResult::Corrupt);
    Arena tiny_arena = arena_create(1);
    arena_allocate(&tiny_arena, tiny_arena.reserved_size, 1);
    CHECK(git_tree_find_path(&repository, root_id, string_literal("foo/x"), &tiny_arena, &entry) == GitResult::ArenaFull);
    CHECK(git_tree_read(&repository, root_id, &tiny_arena, &entries, &entry_count) == GitResult::ArenaFull);
    CHECK(git_tree_list_files(&repository, root_id, &tiny_arena, &files, &file_count, nullptr) == GitResult::ArenaFull);
    CHECK(tiny_arena.used_size == tiny_arena.reserved_size && repository.scratch.used_size == 0 && files == nullptr &&
          entries == nullptr);
    arena_destroy(&tiny_arena);

    // Ignoring case: an entry spelled the same wins; else the one entry that differs only in case.
    repository.is_case_insensitive = true;
    CHECK(test_tree_find_result(&repository, root_id, "FOO/X", &entry) == GitResult::Ok &&
          string_equals(entry.name, string_literal("x")));
    CHECK(test_tree_find_result(&repository, root_id, "A", &entry) == GitResult::Ok &&
          string_equals(entry.name, string_literal("a")));
    CHECK(test_tree_find_result(&repository, root_id, "Foo/README", &entry) == GitResult::Ok &&
          string_equals(entry.name, string_literal("README")));
    CHECK(test_tree_find_result(&repository, root_id, "foo/Readme", &entry) == GitResult::Ok &&
          string_equals(entry.name, string_literal("Readme")));
    CHECK(test_tree_find_result(&repository, root_id, "foo/readme", &entry) == GitResult::NotFound);
    CHECK(test_tree_find_result(&repository, root_id, "SUB/inside", &entry) == GitResult::InSubmodule &&
          string_equals(entry.name, string_literal("sub")));
    CHECK(test_tree_find_result(&repository, root_id, "foo/nope", &entry) == GitResult::NotFound);
    repository.is_case_insensitive = false;

    // Trees that do not follow the format are not used at all.
    uint8_t id_bytes[GIT_SHA1_SIZE];
    memcpy(id_bytes, blob_id.bytes, GIT_SHA1_SIZE);
    const char *bad_starts[] = {"100644 b\0",     "100644 a\0",  "40000 a\0",  "100644 a/b\0", "100644 \0",
                                "100644 .\0",     "100644 ..\0", "10x644 a\0", " a\0",         "100644a\0",
                                "1006440000 a\0", "100644 a",    "-100644 a\0"};
    uint64_t bad_start_sizes[] = {9, 9, 8, 11, 8, 9, 10, 9, 3, 8, 13, 8, 10};
    for (uint32_t index = 0; index < sizeof(bad_start_sizes) / sizeof(bad_start_sizes[0]); index += 1) {
        // A sound entry "b" first, then the entry under test: out of order, twice, or malformed.
        StringBuilder content = string_builder_create(256, &test_arena);
        string_builder_append(&content, String{(const uint8_t *)"100644 b\0", 9});
        string_builder_append(&content, String{id_bytes, GIT_SHA1_SIZE});
        string_builder_append(&content, String{(const uint8_t *)bad_starts[index], bad_start_sizes[index]});
        string_builder_append(&content, String{id_bytes, GIT_SHA1_SIZE});
        GitObjectId bad_id = test_loose_object_write(path, "tree", string_builder_string(&content));
        CHECK(git_tree_read(&repository, bad_id, &test_arena, &entries, &entry_count) == GitResult::Corrupt);
        CHECK(git_tree_list_files(&repository, bad_id, &test_arena, &files, &file_count, nullptr) == GitResult::Corrupt);
        CHECK(test_tree_find_result(&repository, bad_id, "b", &entry) == GitResult::Corrupt);
        CHECK(repository.scratch.used_size == 0);
    }
    for (uint64_t cut_size = 1; cut_size < 9 + GIT_SHA1_SIZE; cut_size += 1) {
        StringBuilder content = string_builder_create(256, &test_arena);
        string_builder_append(&content, String{(const uint8_t *)"100644 b\0", 9});
        string_builder_append(&content, String{id_bytes, GIT_SHA1_SIZE});
        GitObjectId cut_id =
            test_loose_object_write(path, "tree", string_slice(string_builder_string(&content), 0, cut_size));
        CHECK(git_tree_read(&repository, cut_id, &test_arena, &entries, &entry_count) == GitResult::Corrupt);
        CHECK(git_tree_list_files(&repository, cut_id, &test_arena, &files, &file_count, nullptr) == GitResult::Corrupt);
    }
    // A directory that is not there, and one that is a blob.
    TestTreeEntry broken_entries[] = {
        {"100644", "a", blob_id}, {"40000", "gone", test_fake_id(4)}, {"40000", "not-a-tree", blob_id}};
    GitObjectId gone_id = test_tree_write(path, broken_entries, 2);
    CHECK(git_tree_list_files(&repository, gone_id, &test_arena, &files, &file_count, nullptr) == GitResult::ObjectMissing);
    CHECK(test_tree_find_result(&repository, gone_id, "gone/x", &entry) == GitResult::ObjectMissing);
    CHECK(test_tree_find_result(&repository, gone_id, "gone", &entry) == GitResult::Ok);
    CHECK(test_tree_find_result(&repository, gone_id, "a", &entry) == GitResult::Ok);
    broken_entries[1] = broken_entries[2];
    GitObjectId not_a_tree_id = test_tree_write(path, broken_entries, 2);
    CHECK(git_tree_list_files(&repository, not_a_tree_id, &test_arena, &files, &file_count, nullptr) == GitResult::Corrupt);
    CHECK(test_tree_find_result(&repository, not_a_tree_id, "not-a-tree/x", &entry) == GitResult::Corrupt);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// Trees that name the same tree a thousand times, level after level: a few kilobytes on disk that
// stand for 10^9 files, and for 10^12 directories without any file.
static void test_tree_bombs() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "tree-bombs");
    test_git_run(&test_arena, test_root, "git init -q -b main tree-bombs");
    GitObjectId blob_id = test_loose_object_write(path, "blob", string_literal("content\n"));
    GitObjectId empty_tree_id = test_loose_object_write(path, "tree", String{});
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitTreeFile *files = nullptr;
    uint32_t file_count = 0;
    GitTreeEntry entry;
    constexpr uint32_t WIDTH = 1000;
    TestTreeEntry *wide_entries = arena_allocate_array<TestTreeEntry>(&test_arena, WIDTH);
    char(*names)[8] = (char(*)[8])arena_allocate(&test_arena, WIDTH * 8, 1);
    for (uint32_t index = 0; index < WIDTH; index += 1) {
        snprintf(names[index], 8, "n%04u", index);
        wide_entries[index] = {"100644", names[index], blob_id};
    }
    GitObjectId level_id = test_tree_write(path, wide_entries, WIDTH);
    for (uint32_t level = 0; level < 2; level += 1) {
        for (uint32_t index = 0; index < WIDTH; index += 1) wide_entries[index] = {"40000", names[index], level_id};
        level_id = test_tree_write(path, wide_entries, WIDTH);
    }
    uint64_t start = time_now_nanoseconds();
    CHECK(git_tree_list_files(&repository, level_id, &test_arena, &files, &file_count, nullptr) == GitResult::LimitExceeded);
    test_git_print_time("git_tree_list_files refuses a tree of 10^9 files", time_now_nanoseconds() - start);
    CHECK(files == nullptr && file_count == 0 && repository.scratch.used_size == 0);
    CHECK(test_tree_find_result(&repository, level_id, "n0999/n0500/n0001", &entry) == GitResult::Ok);
    level_id = empty_tree_id;
    for (uint32_t level = 0; level < 4; level += 1) {
        for (uint32_t index = 0; index < WIDTH; index += 1) wide_entries[index] = {"40000", names[index], level_id};
        level_id = test_tree_write(path, wide_entries, WIDTH);
    }
    start = time_now_nanoseconds();
    CHECK(git_tree_list_files(&repository, level_id, &test_arena, &files, &file_count, nullptr) == GitResult::LimitExceeded);
    test_git_print_time("git_tree_list_files refuses a tree of 10^12 directories", time_now_nanoseconds() - start);
    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(git_tree_list_files(&repository, level_id, &test_arena, &files, &file_count, &control) == GitResult::Cancelled);
    CHECK(files == nullptr && repository.scratch.used_size == 0);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// As many files as a list may hold, and one more: three trees stand for 64 * 64 * 1024 files.
static void test_tree_file_limit() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "tree-limit");
    test_git_run(&test_arena, test_root, "git init -q -b main tree-limit");
    GitObjectId blob_id = test_loose_object_write(path, "blob", string_literal("content\n"));
    constexpr uint32_t LEAF_WIDTH = 1024;
    constexpr uint32_t DIRECTORY_WIDTH = 64;
    ASSERT(DIRECTORY_WIDTH * DIRECTORY_WIDTH * LEAF_WIDTH == GIT_TREE_FILE_LIMIT);
    TestTreeEntry *entries = arena_allocate_array<TestTreeEntry>(&test_arena, LEAF_WIDTH + 1);
    char(*names)[8] = (char(*)[8])arena_allocate(&test_arena, LEAF_WIDTH * 8, 1);
    for (uint32_t index = 0; index < LEAF_WIDTH; index += 1) {
        snprintf(names[index], 8, "f%04u", index);
        entries[index] = {"100644", names[index], blob_id};
    }
    GitObjectId leaf_id = test_tree_write(path, entries, LEAF_WIDTH);
    for (uint32_t index = 0; index < DIRECTORY_WIDTH; index += 1) {
        snprintf(names[index], 8, "d%02u", index);
        entries[index] = {"40000", names[index], leaf_id};
    }
    GitObjectId middle_id = test_tree_write(path, entries, DIRECTORY_WIDTH);
    for (uint32_t index = 0; index < DIRECTORY_WIDTH; index += 1) entries[index].id = middle_id;
    GitObjectId root_id = test_tree_write(path, entries, DIRECTORY_WIDTH);
    entries[DIRECTORY_WIDTH] = {"100644", "one-more", blob_id};
    GitObjectId larger_root_id = test_tree_write(path, entries, DIRECTORY_WIDTH + 1);

    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitTreeFile *files = nullptr;
    uint32_t file_count = 0;
    uint64_t list_mark = test_arena.used_size;
    uint64_t start = time_now_nanoseconds();
    CHECK(git_tree_list_files(&repository, root_id, &test_arena, &files, &file_count, nullptr) == GitResult::Ok);
    uint64_t elapsed = time_now_nanoseconds() - start;
    CHECK(file_count == GIT_TREE_FILE_LIMIT && repository.scratch.used_size == 0);
    printf("  git_tree_list_files at GIT_TREE_FILE_LIMIT: %.0f ms, %.0f MB of the arena\n", (double)elapsed / 1e6,
           (double)(test_arena.used_size - list_mark) / 1e6);
    if (file_count == GIT_TREE_FILE_LIMIT) {
        CHECK(string_equals(files[0].path, string_literal("d00/d00/f0000")));
        CHECK(string_equals(files[file_count - 1].path, string_literal("d63/d63/f1023")));
        uint32_t ascending_count = 1;
        for (uint32_t file_index = 1; file_index < file_count; file_index += 1) {
            ascending_count += string_compare(files[file_index - 1].path, files[file_index].path) < 0 ? 1 : 0;
        }
        CHECK(ascending_count == file_count);
        CHECK(git_tree_files_find(files, file_count, string_literal("d63/d00/f0512")) == 63u * 64 * 1024 + 512);
    }
    arena_rewind(&test_arena, list_mark);
    CHECK(git_tree_list_files(&repository, larger_root_id, &test_arena, &files, &file_count, nullptr) ==
          GitResult::LimitExceeded);
    CHECK(files == nullptr && file_count == 0 && test_arena.used_size == list_mark && repository.scratch.used_size == 0);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

constexpr uint32_t TEST_DAG_PARENT_LIMIT = 3;

struct TestDagNode {
    uint32_t parent_indices[TEST_DAG_PARENT_LIMIT];   // each smaller than the node's own index
    uint32_t parent_count;
    int64_t committer_time_seconds;
    GitObjectId id;                                   // filled in by test_dag_import
};

// Makes the commits of `nodes` in the repository at `path` with one run of `git fast-import`.
static void test_dag_import(String path, TestDagNode *nodes, uint32_t node_count) {
    uint64_t arena_mark = test_arena.used_size;
    StringBuilder stream = string_builder_create((uint64_t)node_count * 200 + 64, &test_arena);
    for (uint32_t node_index = 0; node_index < node_count; node_index += 1) {
        const TestDagNode *node = &nodes[node_index];
        string_builder_append(&stream, string_literal("reset refs/heads/import\ncommit refs/heads/import\nmark :"));
        string_builder_append_uint64(&stream, node_index + 1);
        string_builder_append(&stream, string_literal("\ncommitter C <c@example.com> "));
        string_builder_append_int64(&stream, node->committer_time_seconds);
        // The number makes commits differ that agree in everything else.
        string_builder_append(&stream, string_literal(" +0000\ndata 9\n"));
        string_builder_append_hexadecimal(&stream, node_index, 8);
        string_builder_append_byte(&stream, '\n');
        for (uint32_t parent_index = 0; parent_index < node->parent_count; parent_index += 1) {
            string_builder_append(&stream, parent_index == 0 ? string_literal("from :") : string_literal("merge :"));
            string_builder_append_uint64(&stream, node->parent_indices[parent_index] + 1);
            string_builder_append_byte(&stream, '\n');
        }
        string_builder_append_byte(&stream, '\n');
    }
    ASSERT(!stream.is_truncated);
    CHECK(test_file_write(test_git_path(&test_arena, path, "import-stream"), string_builder_string(&stream)));
    test_git_run(&test_arena, path, "git fast-import --quiet --force --export-marks=import-marks < import-stream");
    String marks;
    test_file_read(test_git_path(&test_arena, path, "import-marks"), &test_arena, &marks);
    uint32_t mark_count = 0;
    uint64_t offset = 0;
    while (marks.data != nullptr && offset < marks.size) {
        uint64_t line_end_offset = string_find_byte(marks, '\n', offset);
        if (line_end_offset == INVALID_OFFSET) line_end_offset = marks.size;
        String line = string_slice(marks, offset, line_end_offset);
        offset = line_end_offset + 1;
        uint64_t space_offset = string_find_byte(line, ' ', 0);
        uint64_t mark = 0;
        if (space_offset == INVALID_OFFSET || !string_parse_uint64(string_slice(line, 1, space_offset), &mark)) continue;
        if (mark == 0 || mark > node_count) continue;
        nodes[mark - 1].id = test_git_id(string_slice(line, space_offset + 1, line.size), GIT_SHA1_SIZE);
        mark_count += 1;
    }
    CHECK(mark_count == node_count);
    arena_rewind(&test_arena, arena_mark);
}

constexpr uint32_t TEST_DAG_NODE_LIMIT = 192;
constexpr uint32_t TEST_DAG_WORD_COUNT = TEST_DAG_NODE_LIMIT / 64;

struct TestDagModel {
    uint64_t ancestors[TEST_DAG_NODE_LIMIT][TEST_DAG_WORD_COUNT];   // of each node, itself included
};

static bool test_dag_model_has(const uint64_t *set, uint32_t node_index) {
    return ((set[node_index / 64] >> (node_index % 64)) & 1) != 0;
}

static void test_dag_model_create(TestDagModel *model, const TestDagNode *nodes, uint32_t node_count) {
    memset(model, 0, sizeof(*model));
    for (uint32_t node_index = 0; node_index < node_count; node_index += 1) {
        model->ancestors[node_index][node_index / 64] |= 1ull << (node_index % 64);
        for (uint32_t parent_index = 0; parent_index < nodes[node_index].parent_count; parent_index += 1) {
            const uint64_t *parent_set = model->ancestors[nodes[node_index].parent_indices[parent_index]];
            for (uint32_t word = 0; word < TEST_DAG_WORD_COUNT; word += 1)
                model->ancestors[node_index][word] |= parent_set[word];
        }
    }
}

// The best common ancestors of two nodes by their definition: common ancestors that are not an
// ancestor of another common ancestor. Returns how many there are; `*chosen_index` is the one
// git_merge_base must name: the latest committer time, then the smallest object id.
static uint32_t test_dag_model_merge_base(const TestDagModel *model, const TestDagNode *nodes, uint32_t node_count,
                                          uint32_t first_index, uint32_t second_index, uint8_t *is_best,
                                          uint32_t *chosen_index) {
    uint64_t common[TEST_DAG_WORD_COUNT];
    for (uint32_t word = 0; word < TEST_DAG_WORD_COUNT; word += 1) {
        common[word] = model->ancestors[first_index][word] & model->ancestors[second_index][word];
    }
    uint32_t best_count = 0;
    *chosen_index = INVALID_INDEX;
    for (uint32_t candidate = 0; candidate < node_count; candidate += 1) {
        is_best[candidate] = 0;
        if (!test_dag_model_has(common, candidate)) continue;
        bool is_ancestor_of_other = false;
        for (uint32_t other = candidate + 1; other < node_count && !is_ancestor_of_other; other += 1) {
            is_ancestor_of_other =
                test_dag_model_has(common, other) && test_dag_model_has(model->ancestors[other], candidate);
        }
        if (is_ancestor_of_other) continue;
        is_best[candidate] = 1;
        best_count += 1;
        bool is_better = *chosen_index == INVALID_INDEX ||
                         nodes[candidate].committer_time_seconds > nodes[*chosen_index].committer_time_seconds ||
                         (nodes[candidate].committer_time_seconds == nodes[*chosen_index].committer_time_seconds &&
                          memcmp(nodes[candidate].id.bytes, nodes[*chosen_index].id.bytes, GIT_SHA1_SIZE) < 0);
        if (is_better) *chosen_index = candidate;
    }
    return best_count;
}

// Compares the model's best common ancestors of two nodes with `git merge-base --all`.
static bool test_dag_model_equals_git(String path, const TestDagNode *nodes, uint32_t node_count, uint32_t first_index,
                                      uint32_t second_index, const uint8_t *is_best, uint32_t best_count) {
    uint64_t arena_mark = test_arena.used_size;
    uint8_t first_digits[2 * GIT_SHA1_SIZE + 1] = {};
    uint8_t second_digits[2 * GIT_SHA1_SIZE + 1] = {};
    git_object_id_format(nodes[first_index].id, GIT_SHA1_SIZE, first_digits);
    git_object_id_format(nodes[second_index].id, GIT_SHA1_SIZE, second_digits);
    char command[256];
    snprintf(command, sizeof(command), "git merge-base --all %s %s", (const char *)first_digits,
             (const char *)second_digits);
    String output = {};
    int32_t status = test_git_command_run(&test_arena, path, string_from_c_string(command), 1 << 16, &output);
    bool is_equal = (status == 0) == (best_count > 0) && output.size == (uint64_t)best_count * (2 * GIT_SHA1_SIZE + 1);
    for (uint64_t offset = 0; is_equal && offset < output.size; offset += 2 * GIT_SHA1_SIZE + 1) {
        GitObjectId id = test_git_id(string_slice(output, offset, offset + 2 * GIT_SHA1_SIZE), GIT_SHA1_SIZE);
        bool is_found = false;
        for (uint32_t node_index = 0; node_index < node_count && !is_found; node_index += 1) {
            is_found = is_best[node_index] && git_object_id_equals(nodes[node_index].id, id);
        }
        is_equal = is_found;
    }
    arena_rewind(&test_arena, arena_mark);
    return is_equal;
}

// Random histories of every shape against the model, and the model against the git program.
static void test_merge_base_random() {
    uint64_t arena_mark = test_arena.used_size;
    uint64_t seed = 0x6d657267;
    uint32_t graph_count = (uint32_t)test_git_scale(20, 10);
    uint32_t pair_count = (uint32_t)test_git_scale(500, 150);
    TestDagNode *nodes = arena_allocate_array<TestDagNode>(&test_arena, TEST_DAG_NODE_LIMIT);
    TestDagModel *model = (TestDagModel *)arena_allocate(&test_arena, sizeof(TestDagModel), alignof(TestDagModel));
    uint8_t *is_best = arena_allocate(&test_arena, TEST_DAG_NODE_LIMIT, 1);
    uint64_t several_best_count = 0;
    uint64_t not_found_count = 0;
    uint64_t failure_count = 0;
    for (uint32_t graph_index = 0; graph_index < graph_count && failure_count == 0; graph_index += 1) {
        uint64_t random_state = seed + graph_index;
        uint32_t node_count = 8 + (uint32_t)(random_next(&random_state) % (TEST_DAG_NODE_LIMIT - 8));
        // Shapes: how often a commit is a root or a merge, how far back its parents lie, and whether
        // committer times follow history, are all equal, or are random.
        uint32_t root_chance = (uint32_t)(random_next(&random_state) % 3) * 4;
        uint32_t merge_chance = 10 + (uint32_t)(random_next(&random_state) % 60);
        uint32_t reach = 2 + (uint32_t)(random_next(&random_state) % 12);
        uint32_t time_shape = graph_index % 4;
        for (uint32_t node_index = 0; node_index < node_count; node_index += 1) {
            TestDagNode *node = &nodes[node_index];
            *node = {};
            uint32_t chance = (uint32_t)(random_next(&random_state) % 100);
            uint32_t wanted_count =
                node_index == 0 || chance < root_chance ? 0 : (chance < root_chance + merge_chance ? 2 : 1);
            if (wanted_count == 2 && random_next(&random_state) % 8 == 0) wanted_count = 3;
            for (uint32_t parent = 0; parent < wanted_count; parent += 1) {
                uint32_t distance = 1 + (uint32_t)(random_next(&random_state) % reach);
                if (random_next(&random_state) % 16 == 0) distance = 1 + (uint32_t)(random_next(&random_state) % node_index);
                uint32_t parent_index = node_index - minimum(distance, node_index);
                bool is_repeated = false;
                for (uint32_t earlier = 0; earlier < node->parent_count; earlier += 1) {
                    is_repeated = is_repeated || node->parent_indices[earlier] == parent_index;
                }
                if (is_repeated) continue;
                node->parent_indices[node->parent_count] = parent_index;
                node->parent_count += 1;
            }
            int64_t time = 1700000000;
            if (time_shape == 0) time += (int64_t)node_index * 100;
            if (time_shape == 1) time += (int64_t)(node_index / 4) * 100 + (int64_t)(random_next(&random_state) % 3) * 100;
            if (time_shape == 3) time += (int64_t)(random_next(&random_state) % 2000) - 1000;
            node->committer_time_seconds = time;
        }
        char name[64];
        snprintf(name, sizeof(name), "dag-%u", graph_index);
        test_git_run(&test_arena, test_root, "git init -q -b main %s", name);
        String path = test_git_path(&test_arena, test_root, name);
        test_dag_import(path, nodes, node_count);
        test_dag_model_create(model, nodes, node_count);
        GitRepository repository;
        CHECK(git_repository_open(&repository, path) == GitResult::Ok);
        for (uint32_t pair_index = 0; pair_index < pair_count && failure_count == 0; pair_index += 1) {
            uint32_t first_index = (uint32_t)(random_next(&random_state) % node_count);
            uint32_t second_index = (uint32_t)(random_next(&random_state) % node_count);
            if (pair_index % 4 == 0)
                first_index = node_count - 1 - (uint32_t)(random_next(&random_state) % minimum<uint32_t>(node_count, 6));
            if (pair_index % 8 == 0)
                second_index = node_count - 1 - (uint32_t)(random_next(&random_state) % minimum<uint32_t>(node_count, 6));
            uint32_t chosen_index = INVALID_INDEX;
            uint32_t best_count =
                test_dag_model_merge_base(model, nodes, node_count, first_index, second_index, is_best, &chosen_index);
            several_best_count += best_count > 1 ? 1 : 0;
            not_found_count += best_count == 0 ? 1 : 0;
            GitObjectId merge_base_id;
            GitResult result = git_merge_base(&repository, nodes[first_index].id, nodes[second_index].id, UINT32_MAX,
                                              &merge_base_id, nullptr);
            bool is_valid = best_count == 0
                                ? result == GitResult::NotFound && git_object_id_is_zero(merge_base_id)
                                : result == GitResult::Ok && git_object_id_equals(merge_base_id, nodes[chosen_index].id);
            is_valid = is_valid && repository.scratch.used_size == 0;
            if (is_valid && pair_index % 100 == 0) {
                is_valid =
                    test_dag_model_equals_git(path, nodes, node_count, first_index, second_index, is_best, best_count);
            }
            CHECK(is_valid);
            if (!is_valid) {
                failure_count += 1;
                uint32_t named_index = INVALID_INDEX;
                for (uint32_t node_index = 0; node_index < node_count; node_index += 1) {
                    if (git_object_id_equals(nodes[node_index].id, merge_base_id)) named_index = node_index;
                }
                bool is_model_right =
                    test_dag_model_equals_git(path, nodes, node_count, first_index, second_index, is_best, best_count);
                printf(
                    "  merge base: seed 0x%llx graph %u pair %u (nodes %u and %u of %u): result %u names node %u, the model has %u best "
                    "and chooses node %u, and %s with git\n",
                    (unsigned long long)seed, graph_index, pair_index, first_index, second_index, node_count,
                    (uint32_t)result, named_index, best_count, chosen_index, is_model_right ? "agrees" : "disagrees");
            }
        }
        git_repository_close(&repository);
    }
    printf("  merge base pairs with several best common ancestors: %llu, without any: %llu\n",
           (unsigned long long)several_best_count, (unsigned long long)not_found_count);
    uint64_t pair_total = (uint64_t)graph_count * pair_count;
    CHECK(several_best_count * 50 > pair_total && not_found_count * 50 > pair_total);
    arena_rewind(&test_arena, arena_mark);
}

static GitResult test_merge_base_result(GitRepository *repository, GitObjectId first_id, GitObjectId second_id,
                                        uint32_t commit_limit, GitObjectId *merge_base_id) {
    GitResult result = git_merge_base(repository, first_id, second_id, commit_limit, merge_base_id, nullptr);
    CHECK(repository->scratch.used_size == 0);
    CHECK(result == GitResult::Ok || git_object_id_is_zero(*merge_base_id));
    return result;
}

static void test_merge_base_cases() {
    uint64_t arena_mark = test_arena.used_size;
    constexpr uint32_t CHAIN_SIZE = 60;
    constexpr uint32_t CHAIN_START = 10;
    constexpr uint32_t NODE_COUNT = CHAIN_START + CHAIN_SIZE;
    TestDagNode *nodes = arena_allocate_array<TestDagNode>(&test_arena, NODE_COUNT);
    // 0 is a root; 1 and 2 are its children; 3 and 4 each merge 1 and 2, crossing; 5 and 6 are
    // children of 0 with one committer time; 7 and 8 each merge 5 and 6; 9 is another root; then a
    // chain of 60 commits on top of 0.
    nodes[0] = {{}, 0, 100, {}};
    nodes[1] = {{0}, 1, 200, {}};
    nodes[2] = {{0}, 1, 300, {}};
    nodes[3] = {{1, 2}, 2, 400, {}};
    nodes[4] = {{2, 1}, 2, 400, {}};
    nodes[5] = {{0}, 1, 250, {}};
    nodes[6] = {{0}, 1, 250, {}};
    nodes[7] = {{5, 6}, 2, 500, {}};
    nodes[8] = {{6, 5}, 2, 500, {}};
    nodes[9] = {{}, 0, 100, {}};
    for (uint32_t chain_index = 0; chain_index < CHAIN_SIZE; chain_index += 1) {
        nodes[CHAIN_START + chain_index] = {
            {chain_index == 0 ? 0 : CHAIN_START + chain_index - 1}, 1, 1000 + (int64_t)chain_index, {}};
    }
    test_git_run(&test_arena, test_root, "git init -q -b main merge-cases");
    String path = test_git_path(&test_arena, test_root, "merge-cases");
    test_dag_import(path, nodes, NODE_COUNT);
    GitObjectId tip_id = nodes[NODE_COUNT - 1].id;
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitObjectId base_id;

    CHECK(test_merge_base_result(&repository, nodes[3].id, nodes[4].id, 1000, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[2].id));
    CHECK(test_merge_base_result(&repository, nodes[4].id, nodes[3].id, 1000, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[2].id));
    uint32_t smaller = memcmp(nodes[5].id.bytes, nodes[6].id.bytes, GIT_SHA1_SIZE) < 0 ? 5 : 6;
    CHECK(test_merge_base_result(&repository, nodes[7].id, nodes[8].id, 1000, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[smaller].id));
    CHECK(test_merge_base_result(&repository, nodes[8].id, nodes[7].id, 1000, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[smaller].id));
    CHECK(test_merge_base_result(&repository, nodes[3].id, nodes[7].id, 1000, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[0].id));
    CHECK(test_merge_base_result(&repository, tip_id, tip_id, 1000, &base_id) == GitResult::Ok &&
          git_object_id_equals(base_id, tip_id));
    CHECK(test_merge_base_result(&repository, tip_id, nodes[CHAIN_START + 7].id, 1000, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[CHAIN_START + 7].id));
    CHECK(test_merge_base_result(&repository, nodes[CHAIN_START + 7].id, tip_id, 1000, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[CHAIN_START + 7].id));
    CHECK(test_merge_base_result(&repository, nodes[9].id, tip_id, 1000, &base_id) == GitResult::NotFound);
    CHECK(test_merge_base_result(&repository, tip_id, nodes[9].id, 1000, &base_id) == GitResult::NotFound);

    // The chain, the root and the other side are 62 commits: that many must be allowed.
    CHECK(test_merge_base_result(&repository, tip_id, nodes[1].id, CHAIN_SIZE + 2, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[0].id));
    CHECK(test_merge_base_result(&repository, tip_id, nodes[1].id, CHAIN_SIZE + 1, &base_id) == GitResult::LimitExceeded);
    CHECK(test_merge_base_result(&repository, tip_id, nodes[1].id, 3, &base_id) == GitResult::LimitExceeded);
    CHECK(test_merge_base_result(&repository, tip_id, nodes[1].id, 0, &base_id) == GitResult::LimitExceeded);
    CHECK(test_merge_base_result(&repository, tip_id, nodes[CHAIN_START + 50].id, 12, &base_id) == GitResult::Ok);
    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(git_merge_base(&repository, tip_id, nodes[1].id, 1000, &base_id, &control) == GitResult::Cancelled);
    CHECK(git_object_id_is_zero(base_id) && repository.scratch.used_size == 0);

    // Commits the repository does not hold: at the start, and as a parent met on the way.
    uint8_t digits[2 * GIT_SHA1_SIZE + 1] = {};
    git_object_id_format(nodes[CHAIN_START + 5].id, GIT_SHA1_SIZE, digits);
    char text[512];
    snprintf(text, sizeof(text),
             "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904\nparent eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee\n"
             "committer C <c@example.com> 5000 +0000\n\nabsent parent\n");
    GitObjectId cut_off_id = test_loose_object_write(path, "commit", string_from_c_string(text));
    snprintf(text, sizeof(text),
             "tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904\nparent eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee\nparent %s\n"
             "committer C <c@example.com> 5000 +0000\n\none absent parent\n",
             (const char *)digits);
    GitObjectId half_cut_off_id = test_loose_object_write(path, "commit", string_from_c_string(text));
    CHECK(test_merge_base_result(&repository, test_fake_id(1), tip_id, 1000, &base_id) == GitResult::ObjectMissing);
    CHECK(test_merge_base_result(&repository, tip_id, test_fake_id(1), 1000, &base_id) == GitResult::ObjectMissing);
    CHECK(test_merge_base_result(&repository, cut_off_id, tip_id, 1000, &base_id) == GitResult::ObjectMissing);
    CHECK(test_merge_base_result(&repository, tip_id, cut_off_id, 1000, &base_id) == GitResult::ObjectMissing);
    CHECK(test_merge_base_result(&repository, half_cut_off_id, tip_id, 1000, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[CHAIN_START + 5].id));
    CHECK(test_merge_base_result(&repository, half_cut_off_id, nodes[9].id, 1000, &base_id) == GitResult::ObjectMissing);
    GitObjectId tree_id = test_git_id(string_literal("4b825dc642cb6eb9a060e54bf8d69288fbee4904"), GIT_SHA1_SIZE);
    test_git_run(&test_arena, path, "git hash-object -t tree -w /dev/null >/dev/null");
    CHECK(test_merge_base_result(&repository, tree_id, tip_id, 1000, &base_id) == GitResult::Corrupt);
    git_repository_close(&repository);

    // A shallow clone: the histories of the two branches end before they meet.
    uint8_t side_digits[2 * GIT_SHA1_SIZE + 1] = {};
    git_object_id_format(nodes[4].id, GIT_SHA1_SIZE, side_digits);
    git_object_id_format(tip_id, GIT_SHA1_SIZE, digits);
    test_git_run(
        &test_arena, path,
        "git update-ref refs/heads/main %s && git update-ref refs/heads/side %s && git symbolic-ref HEAD refs/heads/main",
        (const char *)digits, (const char *)side_digits);
    test_git_run(&test_arena, test_root, "git clone -q --depth 3 --no-single-branch 'file://%s' merge-shallow",
                 (const char *)path.data);
    CHECK(git_repository_open(&repository, test_git_path(&test_arena, test_root, "merge-shallow")) == GitResult::Ok);
    CHECK(repository.is_shallow);
    CHECK(test_merge_base_result(&repository, tip_id, nodes[4].id, 1000, &base_id) == GitResult::ObjectMissing);
    CHECK(test_merge_base_result(&repository, tip_id, nodes[NODE_COUNT - 3].id, 1000, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[NODE_COUNT - 3].id));
    GitCommit commit;
    CHECK(git_commit_read(&repository, nodes[NODE_COUNT - 3].id, &test_arena, &commit) == GitResult::Ok &&
          commit.parent_count == 1);
    CHECK(git_commit_read(&repository, commit.parent_ids[0], &test_arena, &commit) == GitResult::ObjectMissing);
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root, "git clone -q --depth 100 --no-single-branch 'file://%s' merge-deep",
                 (const char *)path.data);
    CHECK(git_repository_open(&repository, test_git_path(&test_arena, test_root, "merge-deep")) == GitResult::Ok);
    CHECK(test_merge_base_result(&repository, tip_id, nodes[4].id, 1000, &base_id) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, nodes[0].id));
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// A commit that names `parent_count` parents the repository does not hold. Their object ids are
// random, or agree in `equal_offset` and the seven bytes behind it.
static GitObjectId test_wide_commit_write(String path, uint32_t parent_count, uint64_t seed, bool has_equal_bytes,
                                          uint32_t equal_offset) {
    uint64_t arena_mark = test_arena.used_size;
    StringBuilder text = string_builder_create((uint64_t)parent_count * 48 + 256, &test_arena);
    string_builder_append(&text, string_literal("tree 4b825dc642cb6eb9a060e54bf8d69288fbee4904\n"));
    uint64_t random_state = seed;
    for (uint32_t parent_index = 0; parent_index < parent_count; parent_index += 1) {
        uint64_t words[3] = {random_next(&random_state), random_next(&random_state), random_next(&random_state)};
        uint8_t bytes[GIT_SHA1_SIZE];
        memcpy(bytes, words, sizeof(bytes));
        if (has_equal_bytes) memset(bytes + equal_offset, 0x5a, 8);
        string_builder_append(&text, string_literal("parent "));
        for (uint32_t byte_index = 0; byte_index < GIT_SHA1_SIZE; byte_index += 1) {
            string_builder_append_hexadecimal(&text, bytes[byte_index], 2);
        }
        string_builder_append_byte(&text, '\n');
    }
    string_builder_append(&text, string_literal("committer C <c@example.com> 5000 +0000\n\nwide\n"));
    ASSERT(!text.is_truncated);
    GitObjectId id = test_loose_object_write(path, "commit", string_builder_string(&text));
    arena_rewind(&test_arena, arena_mark);
    return id;
}

// A commit names its parents freely: 50000 ids that agree in eight bytes, wherever those lie, must
// cost the walk what 50000 random ids cost it, not a probe past every one of them for each.
static void test_merge_base_wide_commits() {
    uint64_t arena_mark = test_arena.used_size;
    constexpr uint32_t PARENT_COUNT = 50000;
    test_git_run(&test_arena, test_root, "git init -q -b main merge-wide");
    String path = test_git_path(&test_arena, test_root, "merge-wide");
    GitObjectId other_id = test_wide_commit_write(path, 0, 1, false, 0);
    GitObjectId random_id = test_wide_commit_write(path, PARENT_COUNT, 2, false, 0);
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitObjectId base_id;
    GitCommit commit;
    CHECK(git_commit_read(&repository, random_id, &test_arena, &commit) == GitResult::Ok &&
          commit.parent_count == PARENT_COUNT);
    // Two commits are read and no parent: what is timed is the making of the parents' nodes.
    uint64_t random_elapsed = UINT64_MAX;
    uint64_t random_thread_elapsed = UINT64_MAX;
    for (uint32_t run = 0; run < 3; run += 1) {
        TestTimes start = test_times_now();
        CHECK(test_merge_base_result(&repository, random_id, other_id, 2, &base_id) == GitResult::LimitExceeded);
        TestTimes times = test_times_since(start);
        random_elapsed = minimum(random_elapsed, times.clock_nanoseconds);
        random_thread_elapsed = minimum(random_thread_elapsed, times.thread_nanoseconds);
    }
    test_git_print_time("git_merge_base meets 50000 parents with random ids", random_elapsed);
    for (uint32_t equal_offset = 0; equal_offset <= 12; equal_offset += 4) {
        GitObjectId equal_id = test_wide_commit_write(path, PARENT_COUNT, 3 + equal_offset, true, equal_offset);
        TestTimes start = test_times_now();
        CHECK(test_merge_base_result(&repository, equal_id, other_id, 2, &base_id) == GitResult::LimitExceeded);
        TestTimes equal_times = test_times_since(start);
        uint64_t equal_elapsed = equal_times.clock_nanoseconds;
        CHECK(equal_times.thread_nanoseconds < 10 * random_thread_elapsed + 100000000);
        if (equal_offset == 0)
            test_git_print_time("git_merge_base meets 50000 parents that agree in 8 bytes", equal_elapsed);
    }
    // Absent parents end the walk as a boundary does, however many there are.
    CHECK(test_merge_base_result(&repository, random_id, other_id, UINT32_MAX, &base_id) == GitResult::ObjectMissing);
    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(git_merge_base(&repository, random_id, other_id, UINT32_MAX, &base_id, &control) == GitResult::Cancelled);
    CHECK(repository.scratch.used_size == 0);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// Counts what a function answered with little scratch: the right answer, or a refusal for want of
// memory. True when scratch is as the call found it; empties scratch for the next call.
static bool test_scratch_result_count(GitRepository *repository, uint64_t free_size, GitResult result, bool is_right,
                                      uint64_t *result_counts) {
    Arena *scratch = &repository->scratch;
    bool is_valid = scratch->used_size == scratch->reserved_size - free_size;
    arena_rewind(scratch, 0);
    result_counts[(uint32_t)result & 15] += 1;
    if (result == GitResult::Ok) return is_valid && is_right;
    return is_valid && (result == GitResult::TooLarge || result == GitResult::LimitExceeded);
}

// Scratch with little room left, as the tables of a caller inside src/git leave it: every function
// answers what it answers with all of scratch, or refuses, and leaves scratch as it found it.
static void test_little_scratch() {
    uint64_t arena_mark = test_arena.used_size;
    const char *names[2] = {"loose", "packed"};
    uint64_t result_counts[16] = {};
    uint64_t wrong_count = 0;
    for (uint32_t name_index = 0; name_index < 2; name_index += 1) {
        String path = test_git_path(&test_arena, test_root, names[name_index]);
        TestGitObject *objects = nullptr;
        uint32_t object_count = 0;
        test_git_objects_read(&test_arena, path, GIT_SHA1_SIZE, &objects, &object_count);
        GitObjectId head_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD");
        GitObjectId side_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "side");
        GitObjectId tag_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "v1-again");
        GitObjectId tagged_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "v1^{commit}");
        GitObjectId tree_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD^{tree}");
        GitRepository repository;
        CHECK(git_repository_open(&repository, path) == GitResult::Ok);
        Arena *scratch = &repository.scratch;
        GitTreeFile *expected_files = nullptr;
        uint32_t expected_file_count = 0;
        CHECK(git_tree_list_files(&repository, tree_id, &test_arena, &expected_files, &expected_file_count, nullptr) ==
              GitResult::Ok);
        uint64_t free_sizes[] = {0, 1, 40, 300, 2000, 5000, 20000, 70000, 300000, 2 << 20};
        for (uint32_t size_index = 0; size_index < sizeof(free_sizes) / sizeof(free_sizes[0]); size_index += 1) {
            uint64_t free_size = free_sizes[size_index];
            uint64_t fill_size = scratch->reserved_size - free_size;
            uint64_t round_mark = test_arena.used_size;
            for (uint32_t object_index = 0; object_index < object_count; object_index += 1) {
                GitObjectKind kind;
                String content;
                scratch->used_size = fill_size;
                GitResult result = git_object_read(&repository, objects[object_index].id, UINT64_MAX, &test_arena, &kind,
                                                   &content, nullptr);
                bool is_right = kind == objects[object_index].kind && string_equals(content, objects[object_index].content);
                if (result != GitResult::Ok) is_right = content.data == nullptr && test_arena.used_size == round_mark;
                if (!test_scratch_result_count(&repository, free_size, result, is_right, result_counts)) wrong_count += 1;
                uint64_t size = 0;
                scratch->used_size = fill_size;
                result = git_object_read_header(&repository, objects[object_index].id, &kind, &size);
                is_right = kind == objects[object_index].kind && size == objects[object_index].content.size;
                if (!test_scratch_result_count(&repository, free_size, result, is_right, result_counts)) wrong_count += 1;
                arena_rewind(&test_arena, round_mark);
            }
            GitTreeFile *files = nullptr;
            uint32_t file_count = 0;
            scratch->used_size = fill_size;
            GitResult result = git_tree_list_files(&repository, tree_id, &test_arena, &files, &file_count, nullptr);
            bool is_right = file_count == expected_file_count;
            for (uint32_t file_index = 0; file_index < file_count && is_right; file_index += 1) {
                is_right = string_equals(files[file_index].path, expected_files[file_index].path) &&
                           git_object_id_equals(files[file_index].id, expected_files[file_index].id);
            }
            if (result != GitResult::Ok) is_right = files == nullptr && test_arena.used_size == round_mark;
            if (!test_scratch_result_count(&repository, free_size, result, is_right, result_counts)) wrong_count += 1;
            GitTreeEntry *entries = nullptr;
            uint32_t entry_count = 0;
            scratch->used_size = fill_size;
            result = git_tree_read(&repository, tree_id, &test_arena, &entries, &entry_count);
            if (!test_scratch_result_count(&repository, free_size, result, entry_count > 5, result_counts)) wrong_count += 1;
            GitTreeEntry entry;
            scratch->used_size = fill_size;
            result = git_tree_find_path(&repository, tree_id, string_literal("src/deep/er/leaf.c"), &test_arena, &entry);
            is_right = string_equals(entry.name, string_literal("leaf.c"));
            if (!test_scratch_result_count(&repository, free_size, result, is_right, result_counts)) wrong_count += 1;
            GitCommit commit;
            scratch->used_size = fill_size;
            result = git_commit_read(&repository, head_id, &test_arena, &commit);
            is_right = git_object_id_equals(commit.tree_id, tree_id) && commit.parent_count == 1;
            if (!test_scratch_result_count(&repository, free_size, result, is_right, result_counts)) wrong_count += 1;
            GitObjectId commit_id;
            scratch->used_size = fill_size;
            result = git_object_peel_to_commit(&repository, tag_id, &commit_id);
            if (!test_scratch_result_count(&repository, free_size, result, git_object_id_equals(commit_id, tagged_id),
                                           result_counts))
                wrong_count += 1;
            scratch->used_size = fill_size;
            result = git_merge_base(&repository, head_id, side_id, 1000, &commit_id, nullptr);
            if (!test_scratch_result_count(&repository, free_size, result, git_object_id_equals(commit_id, side_id),
                                           result_counts))
                wrong_count += 1;
            scratch->used_size = fill_size;
            result = git_ref_read(&repository, GitRefKind::Tag, string_literal("v1-again"), &commit_id);
            if (!test_scratch_result_count(&repository, free_size, result, git_object_id_equals(commit_id, tagged_id),
                                           result_counts))
                wrong_count += 1;
            GitRef *refs = nullptr;
            uint32_t ref_count = 0;
            scratch->used_size = fill_size;
            result = git_refs_list(&repository, &test_arena, &refs, &ref_count, nullptr);
            is_right = ref_count == 4;
            if (result == GitResult::LimitExceeded) result = GitResult::Ok;
            for (uint32_t ref_index = 0; ref_index < ref_count; ref_index += 1) {
                bool is_tag = refs[ref_index].kind == GitRefKind::Tag;
                bool is_side = string_equals(refs[ref_index].name, string_literal("side"));
                is_right = is_right && git_object_id_equals(refs[ref_index].commit_id,
                                                            is_tag ? tagged_id : (is_side ? side_id : head_id));
            }
            if (!test_scratch_result_count(&repository, free_size, result, is_right || ref_count < 4, result_counts))
                wrong_count += 1;
            arena_rewind(&test_arena, round_mark);
        }
        git_repository_close(&repository);
    }
    CHECK(wrong_count == 0);
    CHECK(result_counts[(uint32_t)GitResult::Ok] > 1000 && result_counts[(uint32_t)GitResult::TooLarge] > 100);
    for (uint32_t result_index = 0; result_index < 12; result_index += 1) {
        if (result_counts[result_index] > 0)
            printf("  little scratch: result %u %llu times\n", result_index,
                   (unsigned long long)result_counts[result_index]);
    }
    arena_rewind(&test_arena, arena_mark);
}

// Runs git commands that rewrite a repository, round after round, until it is told to stop.
struct TestGitDisturber {
    String path;
    std::atomic<bool> is_running;
    std::atomic<bool> should_stop;
    std::atomic<uint32_t> round_count;
    std::atomic<uint32_t> failed_command_count;
};

static void *test_git_disturber_run(void *argument) {
    TestGitDisturber *disturber = (TestGitDisturber *)argument;
    // A commit, refs that move and are packed, HEAD on another branch and back, packs that are
    // replaced by one, a fetch, loose objects that are pruned.
    const char *commands[] = {
        "echo more >> docs/notes.txt && git add -A && git commit -q -m race && git update-ref refs/heads/moving HEAD",
        "git pack-refs --all",
        "git checkout -q side && git checkout -q main",
        "git repack -q -d",
        "git -C ../race-origin commit -q --allow-empty -m upstream && git fetch -q origin",
        "echo again >> src/big.txt && git add -A && git commit -q -m 'race again' && git tag -f -a -m moving moving-tag HEAD >/dev/null",
        "git repack -a -d -q -f --depth=10",
        "git update-ref refs/heads/moving HEAD~1 && git checkout -q --detach && git checkout -q main",
        "git gc -q --prune=now",
    };
    constexpr uint32_t COMMAND_COUNT = sizeof(commands) / sizeof(commands[0]);
    Arena arena = arena_create(1 << 20);
    disturber->is_running.store(true);
    for (uint32_t step = 0; !disturber->should_stop.load(); step += 1) {
        if (test_git_command_run(&arena, disturber->path, string_from_c_string(commands[step % COMMAND_COUNT]), 0,
                                 nullptr) != 0) {
            disturber->failed_command_count.fetch_add(1);
        }
        if (step % COMMAND_COUNT == COMMAND_COUNT - 1) disturber->round_count.fetch_add(1);
        arena_rewind(&arena, 0);
    }
    arena_destroy(&arena);
    return nullptr;
}

struct TestRaceExpectation {
    const TestGitObject *objects;
    uint32_t object_count;
    GitObjectId side_id;
    GitObjectId tagged_id;
    GitObjectId base_id;
    GitObjectId tree_id;
    const GitTreeFile *files;
    uint32_t file_count;
};

// Reads what the commands of the disturber leave alone: the objects of the history as it was, the
// branch "side" and the tags. Returns the name of the first call that did not give the one right
// answer, or nullptr.
static const char *test_race_read(GitRepository *repository, const TestRaceExpectation *expected, uint64_t *random_state,
                                  GitResult *result) {
    uint64_t arena_mark = test_arena.used_size;
    const char *failed_call = nullptr;
    for (uint32_t sample = 0; sample < 24 && failed_call == nullptr; sample += 1) {
        const TestGitObject *object = &expected->objects[random_next(random_state) % expected->object_count];
        GitObjectKind kind;
        String content;
        *result = git_object_read(repository, object->id, UINT64_MAX, &test_arena, &kind, &content, nullptr);
        if (*result != GitResult::Ok || kind != object->kind || !string_equals(content, object->content))
            failed_call = "git_object_read";
        uint64_t size = 0;
        if (failed_call == nullptr) *result = git_object_read_header(repository, object->id, &kind, &size);
        if (failed_call == nullptr && (*result != GitResult::Ok || kind != object->kind || size != object->content.size)) {
            failed_call = "git_object_read_header";
        }
        arena_rewind(&test_arena, arena_mark);
    }
    GitObjectId commit_id = {};
    if (failed_call == nullptr) {
        *result = git_ref_read(repository, GitRefKind::LocalBranch, string_literal("side"), &commit_id);
        if (*result != GitResult::Ok || !git_object_id_equals(commit_id, expected->side_id))
            failed_call = "git_ref_read of a branch";
    }
    if (failed_call == nullptr) {
        *result = git_ref_read(repository, GitRefKind::Tag, string_literal("v1-again"), &commit_id);
        if (*result != GitResult::Ok || !git_object_id_equals(commit_id, expected->tagged_id))
            failed_call = "git_ref_read of a tag";
    }
    if (failed_call == nullptr) {
        *result = git_ref_read(repository, GitRefKind::LocalBranch, string_literal("main"), &commit_id);
        if (*result != GitResult::Ok || git_object_id_is_zero(commit_id)) failed_call = "git_ref_read of the moving branch";
    }
    if (failed_call == nullptr) {
        GitHead head;
        *result = git_head_read(repository, &test_arena, &head);
        bool is_valid = *result == GitResult::Ok && !head.is_unborn && !git_object_id_is_zero(head.commit_id);
        if (is_valid && !head.is_detached) {
            bool is_side = string_equals(head.branch_name, string_literal("side"));
            is_valid = is_side ? git_object_id_equals(head.commit_id, expected->side_id)
                               : string_equals(head.branch_name, string_literal("main"));
        }
        if (!is_valid) failed_call = "git_head_read";
    }
    if (failed_call == nullptr) {
        GitRef *refs = nullptr;
        uint32_t ref_count = 0;
        *result = git_refs_list(repository, &test_arena, &refs, &ref_count, nullptr);
        uint32_t found_count = 0;
        for (uint32_t ref_index = 0; ref_index < ref_count; ref_index += 1) {
            const GitRef *ref = &refs[ref_index];
            bool is_side = ref->kind == GitRefKind::LocalBranch && string_equals(ref->name, string_literal("side"));
            bool is_tag = ref->kind == GitRefKind::Tag && (string_equals(ref->name, string_literal("v1")) ||
                                                           string_equals(ref->name, string_literal("v1-again")));
            bool is_main = ref->kind == GitRefKind::LocalBranch && string_equals(ref->name, string_literal("main"));
            if (is_side && git_object_id_equals(ref->commit_id, expected->side_id)) found_count += 1;
            if (is_tag && git_object_id_equals(ref->commit_id, expected->tagged_id)) found_count += 1;
            if (is_main && !git_object_id_is_zero(ref->commit_id)) found_count += 1;
        }
        if (*result != GitResult::Ok || found_count != 4) failed_call = "git_refs_list";
    }
    if (failed_call == nullptr) {
        *result = git_merge_base(repository, expected->side_id, expected->tagged_id, 1000, &commit_id, nullptr);
        if (*result != GitResult::Ok || !git_object_id_equals(commit_id, expected->base_id)) failed_call = "git_merge_base";
    }
    if (failed_call == nullptr) {
        GitTreeFile *files = nullptr;
        uint32_t file_count = 0;
        *result = git_tree_list_files(repository, expected->tree_id, &test_arena, &files, &file_count, nullptr);
        bool is_equal = *result == GitResult::Ok && file_count == expected->file_count;
        for (uint32_t file_index = 0; file_index < file_count && is_equal; file_index += 1) {
            is_equal = string_equals(files[file_index].path, expected->files[file_index].path) &&
                       git_object_id_equals(files[file_index].id, expected->files[file_index].id);
        }
        if (!is_equal) failed_call = "git_tree_list_files";
    }
    if (failed_call == nullptr && repository->scratch.used_size != 0) failed_call = "scratch";
    arena_rewind(&test_arena, arena_mark);
    return failed_call;
}

// Reads of a repository that stays open, and of one opened for every round of reads, while the git
// program commits, packs refs, switches branches, repacks, fetches and collects garbage in it:
// whatever exists before and after a command is read as it is, at every moment in between.
static void test_reads_during_git_commands() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_copy("loose", "race");
    test_repository_copy("loose", "race-origin");
    test_git_run(&test_arena, path,
                 "git remote add origin ../race-origin && git fetch -q origin && git repack -q -d && "
                 "echo loose >> docs/notes.txt && git add -A && git commit -q -m loose");
    TestRaceExpectation expected = {};
    TestGitObject *objects = nullptr;
    test_git_objects_read(&test_arena, path, GIT_SHA1_SIZE, &objects, &expected.object_count);
    expected.objects = objects;
    expected.side_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "side");
    expected.tagged_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "v1^{commit}");
    expected.base_id = test_git_id(test_git_run(&test_arena, path, "git merge-base side v1"), GIT_SHA1_SIZE);
    expected.tree_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "side^{tree}");
    GitRepository kept_repository;
    CHECK(git_repository_open(&kept_repository, path) == GitResult::Ok);
    GitTreeFile *files = nullptr;
    CHECK(git_tree_list_files(&kept_repository, expected.tree_id, &test_arena, &files, &expected.file_count, nullptr) ==
          GitResult::Ok);
    expected.files = files;

    uint32_t round_count = (uint32_t)test_git_scale(3, 1);
    TestGitDisturber disturber = {};
    disturber.path = path;
    pthread_t thread;
    int32_t thread_result = pthread_create(&thread, nullptr, test_git_disturber_run, &disturber);
    ASSERT(thread_result == 0);
    while (!disturber.is_running.load()) {}
    uint64_t random_state = 0x72616365;
    uint64_t read_round_count = 0;
    const char *failed_call = nullptr;
    const char *failed_repository = "";
    GitResult failed_result = GitResult::Ok;
    while (disturber.round_count.load() < round_count && failed_call == nullptr) {
        failed_call = test_race_read(&kept_repository, &expected, &random_state, &failed_result);
        failed_repository = "the repository that stays open";
        if (failed_call == nullptr) {
            GitRepository fresh_repository;
            failed_result = git_repository_open(&fresh_repository, path);
            failed_repository = "a repository opened meanwhile";
            failed_call = failed_result == GitResult::Ok
                              ? test_race_read(&fresh_repository, &expected, &random_state, &failed_result)
                              : "git_repository_open";
            git_repository_close(&fresh_repository);
        }
        read_round_count += 1;
    }
    disturber.should_stop.store(true);
    pthread_join(thread, nullptr);
    CHECK(failed_call == nullptr);
    if (failed_call != nullptr) {
        printf("  reads during git commands: %s answered wrongly with result %u in %s, in round %llu of the reads\n",
               failed_call, (uint32_t)failed_result, failed_repository, (unsigned long long)read_round_count);
    }
    CHECK(disturber.failed_command_count.load() == 0 && read_round_count >= 10);
    printf("  reads during git commands: %llu rounds of reads during %u rounds of commands\n",
           (unsigned long long)read_round_count, disturber.round_count.load());
    CHECK(test_git_status(&test_arena, path, "git fsck --strict >/dev/null") == 0);
    CHECK(test_race_read(&kept_repository, &expected, &random_state, &failed_result) == nullptr);
    git_repository_close(&kept_repository);
    arena_rewind(&test_arena, arena_mark);
}

// Clones that lack objects on purpose: blobs, and with them trees.
static void test_partial_clones() {
    uint64_t arena_mark = test_arena.used_size;
    String source_path = test_repository_copy("packed", "partial-source");
    test_git_run(&test_arena, source_path,
                 "git config uploadpack.allowFilter true && git config uploadpack.allowAnySHA1InWant true");
    test_git_run(&test_arena, test_root, "git clone -q --no-checkout --filter=blob:none 'file://%s' partial-blobs",
                 (const char *)source_path.data);
    test_git_run(&test_arena, test_root, "git clone -q --no-checkout --filter=tree:0 'file://%s' partial-trees",
                 (const char *)source_path.data);
    GitObjectId head_id = test_git_rev_parse(&test_arena, source_path, GIT_SHA1_SIZE, "HEAD");
    GitObjectId tree_id = test_git_rev_parse(&test_arena, source_path, GIT_SHA1_SIZE, "HEAD^{tree}");
    GitObjectId blob_id = test_git_rev_parse(&test_arena, source_path, GIT_SHA1_SIZE, "HEAD:src/big.txt");
    GitObjectId old_id = test_git_rev_parse(&test_arena, source_path, GIT_SHA1_SIZE, "HEAD~20");
    GitRepository repository;
    GitObjectId base_id;
    GitObjectKind kind;
    uint64_t size;
    GitTreeFile *files = nullptr;
    uint32_t file_count = 0;
    GitTreeEntry entry;

    CHECK(git_repository_open(&repository, test_git_path(&test_arena, test_root, "partial-blobs")) == GitResult::Ok);
    CHECK(repository.is_partial_clone && !repository.is_shallow);
    CHECK(test_object_read_result(&repository, blob_id) == GitResult::ObjectMissing);
    CHECK(git_object_read_header(&repository, blob_id, &kind, &size) == GitResult::ObjectMissing);
    CHECK(git_tree_list_files(&repository, tree_id, &test_arena, &files, &file_count, nullptr) == GitResult::Ok &&
          file_count == 15);
    CHECK(git_tree_find_path(&repository, tree_id, string_literal("src/big.txt"), &test_arena, &entry) == GitResult::Ok);
    CHECK(git_object_id_equals(entry.id, blob_id));
    CHECK(test_merge_base_result(&repository, head_id, old_id, 1000, &base_id) == GitResult::Ok &&
          git_object_id_equals(base_id, old_id));
    git_repository_close(&repository);

    CHECK(git_repository_open(&repository, test_git_path(&test_arena, test_root, "partial-trees")) == GitResult::Ok);
    CHECK(repository.is_partial_clone);
    CHECK(git_tree_list_files(&repository, tree_id, &test_arena, &files, &file_count, nullptr) == GitResult::ObjectMissing);
    CHECK(files == nullptr && repository.scratch.used_size == 0);
    CHECK(git_tree_find_path(&repository, tree_id, string_literal("src/big.txt"), &test_arena, &entry) ==
          GitResult::ObjectMissing);
    GitTreeEntry *entries = nullptr;
    uint32_t entry_count = 0;
    CHECK(git_tree_read(&repository, tree_id, &test_arena, &entries, &entry_count) == GitResult::ObjectMissing);
    CHECK(test_merge_base_result(&repository, head_id, old_id, 1000, &base_id) == GitResult::Ok &&
          git_object_id_equals(base_id, old_id));
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_large_delta_blob() {
    uint64_t arena_mark = test_arena.used_size;
    uint64_t size = 64ull << 20;
    test_git_run(&test_arena, test_root, "git init -q -b main large-blob");
    String path = test_git_path(&test_arena, test_root, "large-blob");
    uint8_t *bytes = arena_allocate(&test_arena, size + 8, 1);
    uint64_t random_state = 64;
    for (uint64_t offset = 0; offset < size; offset += 8) {
        uint64_t value = random_next(&random_state);
        memcpy(bytes + offset, &value, 8);
    }
    String first = {bytes, size};
    CHECK(test_file_write(test_git_path(&test_arena, path, "large.bin"), first));
    // Stored, not deflated: the fixture is about the delta, and deflating random bytes takes seconds.
    test_git_run(&test_arena, path,
                 "git config core.compression 0 && git config pack.compression 0 && "
                 "git add large.bin && git commit -q -m first");
    GitObjectId first_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD:large.bin");
    memcpy(bytes + size, "the end\n", 8);
    memset(bytes + size / 2, 'x', 100);
    String second = {bytes, size + 8};
    CHECK(test_file_write(test_git_path(&test_arena, path, "large.bin"), second));
    test_git_run(&test_arena, path,
                 "git add large.bin && git commit -q -m second && git repack -a -d -f -q --window=5 --depth=5");
    GitObjectId second_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD:large.bin");
    String delta_count =
        test_git_run(&test_arena, path,
                     "git verify-pack -v .git/objects/pack/*.idx | awk '$2 == \"blob\" && NF == 7' | wc -l | tr -d ' '");
    CHECK(string_equals(delta_count, string_literal("1")));
    String delta_id_text = test_git_run(
        &test_arena, path, "git verify-pack -v .git/objects/pack/*.idx | awk '$2 == \"blob\" && NF == 7 { print $1 }'");
    GitObjectId delta_id = test_git_id(delta_id_text, GIT_SHA1_SIZE);
    bool is_first_delta = git_object_id_equals(delta_id, first_id);
    CHECK(is_first_delta || git_object_id_equals(delta_id, second_id));
    uint64_t delta_object_size = is_first_delta ? size : size + 8;

    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitObjectKind kind;
    uint64_t header_size = 0;
    CHECK(git_object_read_header(&repository, delta_id, &kind, &header_size) == GitResult::Ok);
    CHECK(kind == GitObjectKind::Blob && header_size == delta_object_size);
    String content;
    uint64_t pread_count_before = git_pread_call_count.load();
    CHECK(git_object_read(&repository, delta_id, delta_object_size - 1, &test_arena, &kind, &content, nullptr) ==
          GitResult::TooLarge);
    CHECK(git_pread_call_count.load() - pread_count_before <= 8 && repository.scratch.used_size == 0);
    Arena small_arena = arena_create(1 << 20);
    CHECK(git_object_read(&repository, delta_id, UINT64_MAX, &small_arena, &kind, &content, nullptr) ==
          GitResult::ArenaFull);
    CHECK(small_arena.used_size == 0 && repository.scratch.used_size == 0);
    arena_destroy(&small_arena);
    JobControl control = {};
    control.is_cancel_requested.store(true);
    CHECK(git_object_read(&repository, delta_id, UINT64_MAX, &test_arena, &kind, &content, &control) ==
          GitResult::Cancelled);

    // The memory of the second version is used for the first again: restore it before comparing.
    uint64_t read_mark = test_arena.used_size;
    uint64_t start = time_now_nanoseconds();
    CHECK(git_object_read(&repository, second_id, size + 8, &test_arena, &kind, &content, nullptr) == GitResult::Ok);
    uint64_t second_elapsed = time_now_nanoseconds() - start;
    CHECK(kind == GitObjectKind::Blob && string_equals(content, second));
    arena_rewind(&test_arena, read_mark);
    start = time_now_nanoseconds();
    CHECK(git_object_read(&repository, first_id, size, &test_arena, &kind, &content, nullptr) == GitResult::Ok);
    uint64_t first_elapsed = time_now_nanoseconds() - start;
    random_state = 64;
    bool is_first_equal = content.size == size;
    for (uint64_t offset = 0; offset < size && is_first_equal; offset += 8) {
        uint64_t value = random_next(&random_state);
        is_first_equal = memcmp(content.data + offset, &value, 8) == 0;
    }
    CHECK(is_first_equal);
    printf("  64 MB blob stored as a delta: %.0f MB/s; stored whole: %.0f MB/s\n",
           64.0 / ((double)(is_first_delta ? first_elapsed : second_elapsed) / 1e9),
           64.0 / ((double)(is_first_delta ? second_elapsed : first_elapsed) / 1e9));
    CHECK(repository.scratch.used_size == 0 && repository.delta_cache_entry_count == 0);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_stream_append_file(StringBuilder *stream, uint32_t file_index, uint32_t version) {
    char text[128];
    snprintf(text, sizeof(text), "M 100644 inline dir%02u/sub%02u/file%04u.txt\n", file_index % 20, (file_index / 20) % 10,
             file_index);
    string_builder_append(stream, string_from_c_string(text));
    uint8_t content_bytes[4096];
    StringBuilder content = {content_bytes, 0, sizeof(content_bytes), false};
    for (uint32_t line = 0; line < 40; line += 1) {
        snprintf(text, sizeof(text), "file %u line %u revision %u of the text in this line\n", file_index, line,
                 version / (line + 1));
        string_builder_append(&content, string_from_c_string(text));
    }
    ASSERT(!content.is_truncated);
    string_builder_append(stream, string_literal("data "));
    string_builder_append_uint64(stream, content.size);
    string_builder_append_byte(stream, '\n');
    string_builder_append(stream, string_builder_string(&content));
    string_builder_append_byte(stream, '\n');
}

// Reads every object once and prints how fast that went.
static void test_objects_measure(GitRepository *repository, const TestGitObject *objects, uint32_t object_count,
                                 const char *label) {
    uint64_t pread_count_before = git_pread_call_count.load();
    uint64_t system_call_count_before = git_system_call_count.load();
    uint64_t total_size = 0;
    uint64_t failure_count = 0;
    uint64_t start = time_now_nanoseconds();
    for (uint32_t object_index = 0; object_index < object_count; object_index += 1) {
        uint64_t arena_mark = test_arena.used_size;
        GitObjectKind kind;
        String content;
        if (git_object_read(repository, objects[object_index].id, UINT64_MAX, &test_arena, &kind, &content, nullptr) !=
            GitResult::Ok) {
            failure_count += 1;
        }
        total_size += content.size;
        arena_rewind(&test_arena, arena_mark);
    }
    double seconds = (double)(time_now_nanoseconds() - start) / 1e9;
    CHECK(failure_count == 0);
    printf("  %-34s %7u objects %9.0f objects/s %7.1f MB/s %5.2f pread and %5.2f system calls per object\n", label,
           object_count, (double)object_count / seconds, (double)total_size / 1e6 / seconds,
           (double)(git_pread_call_count.load() - pread_count_before) / (double)object_count,
           (double)(git_system_call_count.load() - system_call_count_before) / (double)object_count);
}

// Three times as many packs as may be open, as fetches leave them behind until `git gc` runs, and
// loose objects besides: no object costs the opening of every pack that is closed.
static void test_more_packs_than_open() {
    uint64_t arena_mark = test_arena.used_size;
    uint32_t pack_count = 3 * GIT_OPEN_PACK_LIMIT;
    constexpr uint32_t FILE_COUNT = 150;
    test_git_run(&test_arena, test_root, "git init -q -b main packs");
    String path = test_git_path(&test_arena, test_root, "packs");
    for (uint32_t pack_index = 0; pack_index < pack_count; pack_index += 1) {
        uint64_t stream_mark = test_arena.used_size;
        StringBuilder stream = string_builder_create((uint64_t)FILE_COUNT * 2600 + 65536, &test_arena);
        string_builder_append(
            &stream, string_literal("commit refs/heads/main\ncommitter C <c@example.com> 1700000000 +0000\ndata 5\npack\n"));
        if (pack_index > 0) string_builder_append(&stream, string_literal("from refs/heads/main^0\n"));
        for (uint32_t file_index = 0; file_index < FILE_COUNT; file_index += 1) {
            test_stream_append_file(&stream, pack_index * FILE_COUNT + file_index, pack_index);
        }
        string_builder_append_byte(&stream, '\n');
        ASSERT(!stream.is_truncated);
        CHECK(test_file_write(test_git_path(&test_arena, test_root, "packs-stream"), string_builder_string(&stream)));
        test_git_run(&test_arena, path, "git fast-import --quiet < ../packs-stream");
        arena_rewind(&test_arena, stream_mark);
    }
    for (uint32_t loose_index = 0; loose_index < 40; loose_index += 1) {
        char text[32];
        snprintf(text, sizeof(text), "loose %u\n", loose_index);
        test_loose_object_write(path, "blob", string_from_c_string(text));
    }
    TestGitObject *objects = nullptr;
    uint32_t object_count = 0;
    test_git_objects_read(&test_arena, path, GIT_SHA1_SIZE, &objects, &object_count);
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(repository.packs.count == pack_count && object_count > pack_count * FILE_COUNT);

    uint64_t system_call_count = git_system_call_count.load();
    uint64_t start = time_now_nanoseconds();
    uint32_t wrong_count = 0;
    for (uint32_t object_index = 0; object_index < object_count; object_index += 1) {
        const TestGitObject *object = &objects[object_index];
        wrong_count += test_object_is(&repository, object->id, object->kind, object->content) ? 0 : 1;
    }
    double calls_per_object = (double)(git_system_call_count.load() - system_call_count) / object_count;
    printf(
        "%u packs of %u objects, %u may be open:\n  every object in id order: %.0f objects/s, %.1f system calls per object\n",
        pack_count, object_count / pack_count, GIT_OPEN_PACK_LIMIT,
        (double)object_count / ((double)(time_now_nanoseconds() - start) / 1e9), calls_per_object);
    CHECK(wrong_count == 0);
    CHECK(repository.open_pack_count == GIT_OPEN_PACK_LIMIT && repository.scratch.used_size == 0);
    // One pack that is always open costs about 20 calls per object of this kind.
    CHECK(calls_per_object < 60);

    constexpr uint32_t ABSENT_COUNT = 1000;
    system_call_count = git_system_call_count.load();
    start = time_now_nanoseconds();
    uint32_t missing_count = 0;
    for (uint32_t index = 0; index < ABSENT_COUNT; index += 1) {
        GitObjectKind kind;
        uint64_t size;
        missing_count +=
            git_object_read_header(&repository, test_fake_id(index), &kind, &size) == GitResult::ObjectMissing ? 1 : 0;
    }
    double calls_per_absent_object = (double)(git_system_call_count.load() - system_call_count) / ABSENT_COUNT;
    printf("  %u objects the repository does not hold: %.1f ms, %.1f system calls per object\n", ABSENT_COUNT,
           (double)(time_now_nanoseconds() - start) / 1e6, calls_per_absent_object);
    CHECK(missing_count == ABSENT_COUNT);
    CHECK(calls_per_absent_object < 40);

    // An index file that names one object wrongly, and is mended in place: the object is back, also
    // for a repository that first read the file while it was wrong.
    String index_path = test_git_run(&test_arena, path, "ls \"$PWD\"/.git/objects/pack/*.idx | head -1");
    String index_content;
    test_file_read(index_path, &test_arena, &index_content);
    constexpr uint64_t INDEX_IDS_OFFSET = 8 + 256 * 4;
    CHECK(index_content.data != nullptr && index_content.size > INDEX_IDS_OFFSET + GIT_SHA1_SIZE);
    if (index_content.data != nullptr && index_content.size > INDEX_IDS_OFFSET + GIT_SHA1_SIZE) {
        GitObjectId hidden_id = {};
        memcpy(hidden_id.bytes, index_content.data + INDEX_IDS_OFFSET, GIT_SHA1_SIZE);
        String damaged_content = string_copy(index_content, &test_arena);
        ((uint8_t *)damaged_content.data)[INDEX_IDS_OFFSET + 1] ^= 0x80;
        test_git_run(&test_arena, path, "chmod u+w .git/objects/pack/*.idx");
        CHECK(test_file_write(index_path, damaged_content));
        GitRepository fresh_repository;
        CHECK(git_repository_open(&fresh_repository, path) == GitResult::Ok);
        GitObjectKind kind;
        uint64_t size;
        CHECK(git_object_read_header(&fresh_repository, hidden_id, &kind, &size) == GitResult::ObjectMissing);
        CHECK(git_object_read_header(&repository, hidden_id, &kind, &size) == GitResult::ObjectMissing);
        CHECK(test_file_write(index_path, index_content));
        CHECK(git_object_read_header(&fresh_repository, hidden_id, &kind, &size) == GitResult::Ok);
        CHECK(git_object_read_header(&repository, hidden_id, &kind, &size) == GitResult::Ok);
        git_repository_close(&fresh_repository);
    }

    // A pack that arrives later is found: what was read of the others says nothing about it.
    test_git_run(&test_arena, path,
                 "echo later > later.txt && git add later.txt && git commit -q -m later && git repack -q -d");
    CHECK(test_object_is(&repository, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD:later.txt"),
                         GitObjectKind::Blob, string_literal("later\n")));
    CHECK(repository.packs.count == pack_count + 1);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_large_history() {
    uint64_t arena_mark = test_arena.used_size;
    uint32_t file_count = (uint32_t)test_git_scale(2000, 200);
    uint32_t commit_count = (uint32_t)test_git_scale(700, 100);
    constexpr uint32_t DEEP_LEVEL_COUNT = 40;
    test_git_run(&test_arena, test_root, "git init -q -b main history && git init -q -b main history-loose");
    String path = test_git_path(&test_arena, test_root, "history");
    StringBuilder stream =
        string_builder_create(((uint64_t)file_count + 3 * (uint64_t)commit_count) * 2600 + 65536, &test_arena);
    StringBuilder deep_path = string_builder_create(1024, &test_arena);
    string_builder_append(&deep_path, string_literal("deep"));
    for (uint32_t level = 0; level < DEEP_LEVEL_COUNT; level += 1) {
        string_builder_append(&deep_path, string_literal("/level"));
        string_builder_append_uint64(&deep_path, level);
    }
    string_builder_append(&deep_path, string_literal("/leaf.txt"));
    uint64_t random_state = 2000;
    for (uint32_t commit_index = 0; commit_index < commit_count; commit_index += 1) {
        string_builder_append(&stream, string_literal("commit refs/heads/main\ncommitter C <c@example.com> "));
        string_builder_append_uint64(&stream, 1700000000 + commit_index * 60);
        string_builder_append(&stream, string_literal(" +0000\ndata 7\ncommit\n"));
        if (commit_index == 0) {
            for (uint32_t file_index = 0; file_index < file_count; file_index += 1)
                test_stream_append_file(&stream, file_index, 0);
            string_builder_append(&stream, string_literal("M 100644 inline "));
            string_builder_append(&stream, string_builder_string(&deep_path));
            string_builder_append(&stream, string_literal("\ndata 5\nleaf\n\n"));
        } else {
            for (uint32_t change = 0; change < 3; change += 1) {
                test_stream_append_file(&stream, (uint32_t)(random_next(&random_state) % file_count), commit_index);
            }
            if (commit_index % 50 == 0) {
                char text[128];
                uint32_t removed_index = (uint32_t)(random_next(&random_state) % file_count);
                snprintf(text, sizeof(text), "D dir%02u/sub%02u/file%04u.txt\n", removed_index % 20,
                         (removed_index / 20) % 10, removed_index);
                string_builder_append(&stream, string_from_c_string(text));
            }
        }
        string_builder_append_byte(&stream, '\n');
    }
    ASSERT(!stream.is_truncated);
    CHECK(test_file_write(test_git_path(&test_arena, test_root, "history-stream"), string_builder_string(&stream)));
    test_git_run(&test_arena, path, "git fast-import --quiet < ../history-stream");

    TestGitObject *objects = nullptr;
    uint32_t object_count = 0;
    test_git_objects_read(&test_arena, path, GIT_SHA1_SIZE, &objects, &object_count);
    CHECK(object_count > commit_count * 4);
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(test_objects_equal(&repository, objects, object_count));
    CHECK(test_tree_files_equal_git(&repository, "HEAD"));
    CHECK(test_tree_files_equal_git(&repository, "HEAD~50"));
    printf("reading every object%s:\n", test_git_scale(1, 0) == 1 ? "" : " (reduced)");
    test_objects_measure(&repository, objects, object_count, "pack of git fast-import");

    GitObjectId tree_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD^{tree}");
    GitTreeEntry entry;
    uint32_t find_count = (uint32_t)test_git_scale(2000, 50);
    uint64_t pread_count_before = git_pread_call_count.load();
    uint64_t start = time_now_nanoseconds();
    for (uint32_t find_index = 0; find_index < find_count; find_index += 1) {
        uint64_t find_mark = test_arena.used_size;
        CHECK(git_tree_find_path(&repository, tree_id, string_builder_string(&deep_path), &test_arena, &entry) ==
              GitResult::Ok);
        CHECK(string_equals(entry.name, string_literal("leaf.txt")) && entry.mode == GIT_MODE_FILE);
        arena_rewind(&test_arena, find_mark);
    }
    test_git_print_rate("git_tree_find_path, 42 components deep", find_count, time_now_nanoseconds() - start);
    printf("  %-58s %10.1f\n", "pread calls per git_tree_find_path",
           (double)(git_pread_call_count.load() - pread_count_before) / (double)find_count);

    // The same objects loose, and in a pack with longer delta chains, read through the open repository.
    test_git_run(&test_arena, path, "git -C ../history-loose unpack-objects -q < $(ls .git/objects/pack/*.pack)");
    GitRepository loose_repository;
    CHECK(git_repository_open(&loose_repository, test_git_path(&test_arena, test_root, "history-loose")) == GitResult::Ok);
    CHECK(test_objects_equal(&loose_repository, objects, object_count));
    test_objects_measure(&loose_repository, objects, object_count, "loose objects");
    git_repository_close(&loose_repository);
    // The pack is replaced while the repository holds it open: the objects stay readable through
    // the open files, and a repository opened now reads the new pack.
    test_git_run(&test_arena, path, "git repack -a -d -f -q --depth=50 --window=10");
    CHECK(test_objects_equal(&repository, objects, object_count));
    git_repository_close(&repository);
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(test_objects_equal(&repository, objects, object_count));
    test_objects_measure(&repository, objects, object_count, "pack of git repack --depth=50");
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_large_tree_and_merge_base() {
    uint64_t arena_mark = test_arena.used_size;
    uint32_t file_count = (uint32_t)test_git_scale(100000, 4000);
    uint32_t commit_count = (uint32_t)test_git_scale(100000, 4000);
    test_git_run(&test_arena, test_root, "git init -q -b main large");
    String path = test_git_path(&test_arena, test_root, "large");
    StringBuilder stream =
        string_builder_create((uint64_t)file_count * 80 + (uint64_t)commit_count * 160 + 65536, &test_arena);
    string_builder_append(&stream, string_literal("blob\nmark :1\ndata 5\nfile\n\n"));
    string_builder_append(
        &stream, string_literal("commit refs/heads/files\ncommitter C <c@example.com> 1700000000 +0000\ndata 6\nfiles\n\n"));
    char text[160];
    for (uint32_t file_index = 0; file_index < file_count; file_index += 1) {
        snprintf(text, sizeof(text), "M 100644 :1 directory%03u/part%02u/file%06u.txt\n", file_index % 100,
                 (file_index / 100) % 20, file_index);
        string_builder_append(&stream, string_from_c_string(text));
    }
    string_builder_append_byte(&stream, '\n');
    // Two lines of history that share only their first commit, with committer times in turns, and a
    // merge of the two at the end: nothing but the whole history tells that the first commit is the
    // merge base of the two tips.
    string_builder_append(&stream,
                          string_literal("commit refs/heads/first\nmark :2\ncommitter C <c@example.com> 1700000000 +0000\n"
                                         "data 5\nroot\nM 100644 :1 file\n\n"));
    uint32_t side_size = (commit_count - 1) / 2;
    for (uint32_t side = 0; side < 2; side += 1) {
        for (uint32_t commit_index = 0; commit_index < side_size; commit_index += 1) {
            snprintf(text, sizeof(text), "commit refs/heads/%s\ncommitter C <c@example.com> %u +0000\ndata 7\ncommit\n%s\n",
                     side == 0 ? "first" : "second", 1700000001 + commit_index * 2 + side,
                     commit_index == 0 ? "from :2\n" : "");
            string_builder_append(&stream, string_from_c_string(text));
        }
    }
    ASSERT(!stream.is_truncated);
    CHECK(test_file_write(test_git_path(&test_arena, test_root, "large-stream"), string_builder_string(&stream)));
    test_git_run(&test_arena, path, "git fast-import --quiet < ../large-stream");
    GitObjectId tree_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "files^{tree}");
    GitObjectId first_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "first");
    GitObjectId second_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "second");
    GitObjectId root_id = test_git_id(test_git_run(&test_arena, path, "git merge-base first second"), GIT_SHA1_SIZE);
    printf("large tree and history%s:\n", test_git_scale(1, 0) == 1 ? "" : " (reduced)");

    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitTreeFile *files = nullptr;
    uint32_t listed_count = 0;
    uint64_t pread_count_before = git_pread_call_count.load();
    uint64_t list_mark = test_arena.used_size;
    uint64_t start = time_now_nanoseconds();
    uint64_t thread_start = test_thread_time_nanoseconds();
    CHECK(git_tree_list_files(&repository, tree_id, &test_arena, &files, &listed_count, nullptr) == GitResult::Ok);
    uint64_t thread_elapsed = test_thread_time_nanoseconds() - thread_start;
    uint64_t elapsed = time_now_nanoseconds() - start;
    CHECK(listed_count == file_count);
    snprintf(text, sizeof(text), "git_tree_list_files, %u files", file_count);
    test_git_print_time(text, elapsed);
    printf("  %-58s %10.0f files per second, %llu pread calls, %.1f MB of the arena\n", "",
           (double)file_count / ((double)elapsed / 1e9),
           (unsigned long long)(git_pread_call_count.load() - pread_count_before),
           (double)(test_arena.used_size - list_mark) / 1e6);
    CHECK(thread_elapsed < 20ull * 1000000000);
    start = time_now_nanoseconds();
    uint32_t found_count = 0;
    for (uint32_t file_index = 0; file_index < listed_count; file_index += 1) {
        found_count += git_tree_files_find(files, listed_count, files[file_index].path) == file_index ? 1 : 0;
    }
    test_git_print_rate("git_tree_files_find", listed_count, time_now_nanoseconds() - start);
    CHECK(found_count == listed_count);
    CHECK(test_tree_files_equal_git(&repository, "files"));

    GitObjectId base_id;
    pread_count_before = git_pread_call_count.load();
    start = time_now_nanoseconds();
    thread_start = test_thread_time_nanoseconds();
    CHECK(git_merge_base(&repository, first_id, second_id, UINT32_MAX, &base_id, nullptr) == GitResult::Ok);
    thread_elapsed = test_thread_time_nanoseconds() - thread_start;
    elapsed = time_now_nanoseconds() - start;
    CHECK(git_object_id_equals(base_id, root_id) && repository.scratch.used_size == 0);
    snprintf(text, sizeof(text), "git_merge_base across %u commits", 2 * side_size + 1);
    test_git_print_time(text, elapsed);
    printf("  %-58s %10.0f commits per second, %.2f pread calls per commit\n", "",
           (double)(2 * side_size + 1) / ((double)elapsed / 1e9),
           (double)(git_pread_call_count.load() - pread_count_before) / (double)(2 * side_size + 1));
    CHECK(thread_elapsed < 60ull * 1000000000);
    CHECK(git_merge_base(&repository, second_id, first_id, 2 * side_size + 1, &base_id, nullptr) == GitResult::Ok);
    CHECK(git_object_id_equals(base_id, root_id));
    CHECK(git_merge_base(&repository, first_id, second_id, 2 * side_size, &base_id, nullptr) == GitResult::LimitExceeded);
    start = time_now_nanoseconds();
    CHECK(git_merge_base(&repository, first_id, second_id, 1000, &base_id, nullptr) == GitResult::LimitExceeded);
    test_git_print_time("git_merge_base gives up after 1000 commits", time_now_nanoseconds() - start);
    CHECK(git_object_id_is_zero(base_id) && repository.scratch.used_size == 0);
    // A tip and its own distant ancestor: found without walking past it.
    start = time_now_nanoseconds();
    CHECK(git_merge_base(&repository, first_id, root_id, UINT32_MAX, &base_id, nullptr) == GitResult::Ok);
    test_git_print_time("git_merge_base of a tip and its first commit", time_now_nanoseconds() - start);
    CHECK(git_object_id_equals(base_id, root_id));
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

struct TestDamageFile {
    String path;
    String content;
    GitObjectId loose_id;   // zero for the files of a pack
    bool is_pack;
    bool is_pack_index;
};

// Puts `content` in the place of a file: into the file itself, which a repository that holds it
// open sees at once, or as a new file under the old name, which it does not.
static void test_damage_file_write(const TestDamageFile *file, String content, bool is_in_place) {
    if (is_in_place) {
        CHECK(test_file_write(file->path, content));
        return;
    }
    char new_path[1100];
    snprintf(new_path, sizeof(new_path), "%s.new", (const char *)file->path.data);
    CHECK(test_file_write(string_from_c_string(new_path), content));
    CHECK(rename(new_path, (const char *)file->path.data) == 0);
}

struct TestDamageCounts {
    uint64_t result_counts[16];
    uint64_t wrong_header_count;
    uint64_t wrong_count;
};

// Reads one object and its header. Whatever is not an error must be what the undamaged repository holds.
static void test_damaged_object_read(GitRepository *repository, const TestGitObject *object, TestDamageCounts *counts) {
    uint64_t arena_mark = test_arena.used_size;
    GitObjectKind kind = GitObjectKind::None;
    String content = {};
    GitResult result = git_object_read(repository, object->id, UINT64_MAX, &test_arena, &kind, &content, nullptr);
    counts->result_counts[(uint32_t)result & 15] += 1;
    bool is_valid = repository->scratch.used_size == 0;
    if (result == GitResult::Ok) {
        is_valid = is_valid && kind == object->kind && string_equals(content, object->content);
    } else {
        is_valid =
            is_valid && content.data == nullptr && test_arena.used_size == arena_mark &&
            (result == GitResult::Corrupt || result == GitResult::ObjectMissing || result == GitResult::UnsupportedFormat ||
             result == GitResult::TooLarge || result == GitResult::ArenaFull);
    }
    uint64_t size = 0;
    GitResult header_result = git_object_read_header(repository, object->id, &kind, &size);
    is_valid = is_valid && repository->scratch.used_size == 0;
    // The header is not checked against the object id, so damage can show in it.
    if (header_result == GitResult::Ok && (kind != object->kind || size != object->content.size))
        counts->wrong_header_count += 1;
    if (!is_valid) counts->wrong_count += 1;
    arena_rewind(&test_arena, arena_mark);
}

// Thousands of damages to the files of the object database, each undone before the next: whatever
// a repository opened before the damage and one opened after it answer is an error or the truth.
static void test_damaged_objects() {
    uint64_t arena_mark = test_arena.used_size;
    uint64_t seed = 0x0b1ec75;
    uint32_t round_count = (uint32_t)test_git_scale(2500, 250);
    String path = test_repository_copy("loose", "damage");
    test_git_run(&test_arena, path,
                 "git repack -a -d -q --depth=20 --window=20 && echo later >> docs/notes.txt && git add -A && "
                 "git commit -q -m 'in a second pack' && git repack -d -q && echo loose >> src/big.txt && "
                 "echo loose > foo/loose && git add -A && git commit -q -m loose && git tag -a -m loose loose-tag && "
                 "chmod -R u+w .git/objects");
    CHECK(test_path_equals_git(path));
    TestGitObject *objects = nullptr;
    uint32_t object_count = 0;
    test_git_objects_read(&test_arena, path, GIT_SHA1_SIZE, &objects, &object_count);
    GitObjectId head_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD");
    GitObjectId side_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "side");
    GitObjectId tag_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "loose-tag");
    GitObjectId tree_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD^{tree}");

    String listing = test_git_run(&test_arena, path, "find \"$PWD/.git/objects\" -type f | sort");
    TestDamageFile *files = arena_allocate_array<TestDamageFile>(&test_arena, 1024);
    uint32_t file_count = 0;
    uint32_t pack_file_count = 0;
    uint64_t offset = 0;
    while (offset < listing.size && file_count < 1024) {
        uint64_t end_offset = string_find_byte(listing, '\n', offset);
        if (end_offset == INVALID_OFFSET) end_offset = listing.size;
        TestDamageFile *file = &files[file_count];
        file->path = string_copy(string_slice(listing, offset, end_offset), &test_arena);
        offset = end_offset + 1;
        file->is_pack = string_ends_with(file->path, string_literal(".pack"));
        file->is_pack_index = string_ends_with(file->path, string_literal(".idx"));
        bool is_loose =
            file->path.size > 60 && file->path.data[file->path.size - 39] == '/' && !file->is_pack && !file->is_pack_index;
        if (!file->is_pack && !file->is_pack_index && !is_loose) continue;
        if (is_loose) {
            uint8_t digits[2 * GIT_SHA1_SIZE];
            memcpy(digits, file->path.data + file->path.size - 41, 2);
            memcpy(digits + 2, file->path.data + file->path.size - 38, 38);
            file->loose_id = test_git_id(String{digits, sizeof(digits)}, GIT_SHA1_SIZE);
        } else {
            pack_file_count += 1;
        }
        test_file_read(file->path, &test_arena, &file->content);
        CHECK(file->content.data != nullptr && file->content.size > 0);
        file_count += 1;
    }
    // The files of the packs come last in the sorted listing.
    CHECK(pack_file_count == 4 && file_count > pack_file_count + 4 && files[file_count - 1].is_pack);
    uint32_t loose_file_count = file_count - pack_file_count;

    GitRepository kept_repository;
    CHECK(git_repository_open(&kept_repository, path) == GitResult::Ok);
    GitTreeFile *expected_files = nullptr;
    uint32_t expected_file_count = 0;
    CHECK(git_tree_list_files(&kept_repository, tree_id, &test_arena, &expected_files, &expected_file_count, nullptr) ==
          GitResult::Ok);
    GitObjectId expected_base_id;
    CHECK(git_merge_base(&kept_repository, head_id, side_id, 1000, &expected_base_id, nullptr) == GitResult::Ok);
    GitCommit expected_commit;
    CHECK(git_commit_read(&kept_repository, head_id, &test_arena, &expected_commit) == GitResult::Ok);

    TestDamageCounts fresh_counts = {};
    TestDamageCounts kept_counts = {};
    TestDamageCounts restored_counts = {};
    uint64_t parsed_ok_count = 0;
    uint64_t parsed_error_count = 0;
    uint64_t failure_count = 0;
    for (uint32_t round = 0; round < round_count && failure_count == 0; round += 1) {
        uint64_t round_mark = test_arena.used_size;
        uint64_t random_state = seed + round;
        uint32_t chance = (uint32_t)(random_next(&random_state) % 100);
        uint32_t target_indices[2];
        uint32_t target_count = 1;
        if (chance < 35) {
            target_indices[0] = loose_file_count + (uint32_t)(random_next(&random_state) % pack_file_count);
        } else if (chance < 70) {
            target_indices[0] = (uint32_t)(random_next(&random_state) % loose_file_count);
        } else if (chance < 85) {
            // Both files of one pack: the listing holds them next to each other.
            target_indices[0] = loose_file_count + 2 * (uint32_t)(random_next(&random_state) % (pack_file_count / 2));
            target_indices[1] = target_indices[0] + 1;
            target_count = 2;
        } else {
            target_indices[0] = (uint32_t)(random_next(&random_state) % loose_file_count);
            target_indices[1] = loose_file_count + (uint32_t)(random_next(&random_state) % pack_file_count);
            target_count = 2;
        }
        const char *labels[2] = {"", ""};
        bool is_in_place = random_next(&random_state) % 2 == 0;
        for (uint32_t target = 0; target < target_count; target += 1) {
            const TestDamageFile *file = &files[target_indices[target]];
            if (random_next(&random_state) % 6 == 0) {
                labels[target] = "removed";
                CHECK(unlink((const char *)file->path.data) == 0);
            } else {
                String damaged = test_damage_apply(file->content, &random_state, &test_arena, &labels[target]);
                test_damage_file_write(file, damaged, is_in_place);
            }
        }

        GitRepository fresh_repository;
        bool is_valid = git_repository_open(&fresh_repository, path) == GitResult::Ok;
        uint64_t wrong_count_before = fresh_counts.wrong_count + kept_counts.wrong_count + restored_counts.wrong_count;
        if (is_valid) {
            // Every object in one round of eight, else a sample and the object of a damaged loose file.
            for (uint32_t object_index = 0; object_index < object_count; object_index += 1) {
                bool is_read = round % 8 == 0 || random_next(&random_state) % 8 == 0 ||
                               git_object_id_equals(objects[object_index].id, files[target_indices[0]].loose_id);
                if (is_read) test_damaged_object_read(&fresh_repository, &objects[object_index], &fresh_counts);
            }
            GitTreeFile *listed_files = nullptr;
            uint32_t listed_count = 0;
            GitResult result =
                git_tree_list_files(&fresh_repository, tree_id, &test_arena, &listed_files, &listed_count, nullptr);
            if (result == GitResult::Ok) {
                is_valid = is_valid && listed_count == expected_file_count;
                for (uint32_t file_index = 0; file_index < listed_count && is_valid; file_index += 1) {
                    is_valid = string_equals(listed_files[file_index].path, expected_files[file_index].path) &&
                               git_object_id_equals(listed_files[file_index].id, expected_files[file_index].id) &&
                               listed_files[file_index].mode == expected_files[file_index].mode;
                }
            }
            parsed_ok_count += result == GitResult::Ok ? 1 : 0;
            parsed_error_count += result == GitResult::Ok ? 0 : 1;
            is_valid = is_valid && (result == GitResult::Ok || result == GitResult::Corrupt ||
                                    result == GitResult::ObjectMissing || result == GitResult::UnsupportedFormat);
            GitObjectId base_id;
            result = git_merge_base(&fresh_repository, head_id, side_id, 1000, &base_id, nullptr);
            is_valid =
                is_valid && (result == GitResult::Ok ? git_object_id_equals(base_id, expected_base_id)
                                                     : result == GitResult::Corrupt || result == GitResult::ObjectMissing ||
                                                           result == GitResult::UnsupportedFormat);
            parsed_ok_count += result == GitResult::Ok ? 1 : 0;
            parsed_error_count += result == GitResult::Ok ? 0 : 1;
            GitCommit commit;
            result = git_commit_read(&fresh_repository, head_id, &test_arena, &commit);
            is_valid = is_valid && (result == GitResult::Ok
                                        ? git_object_id_equals(commit.tree_id, expected_commit.tree_id) &&
                                              commit.committer_time_seconds == expected_commit.committer_time_seconds &&
                                              string_equals(commit.summary, expected_commit.summary)
                                        : result == GitResult::Corrupt || result == GitResult::ObjectMissing ||
                                              result == GitResult::UnsupportedFormat);
            GitObjectId peeled_id;
            result = git_object_peel_to_commit(&fresh_repository, tag_id, &peeled_id);
            is_valid =
                is_valid && (result == GitResult::Ok ? git_object_id_equals(peeled_id, head_id)
                                                     : result == GitResult::Corrupt || result == GitResult::ObjectMissing ||
                                                           result == GitResult::UnsupportedFormat);
            is_valid = is_valid && fresh_repository.scratch.used_size == 0;
        }
        git_repository_close(&fresh_repository);

        uint32_t sample_count = 24;
        uint64_t sample_state = random_state;
        for (uint32_t sample = 0; sample < sample_count; sample += 1) {
            test_damaged_object_read(&kept_repository, &objects[random_next(&random_state) % object_count], &kept_counts);
        }
        // The object of a damaged loose file is among those read.
        for (uint32_t object_index = 0; object_index < object_count; object_index += 1) {
            if (git_object_id_equals(objects[object_index].id, files[target_indices[0]].loose_id)) {
                test_damaged_object_read(&kept_repository, &objects[object_index], &kept_counts);
            }
        }
        for (uint32_t target = 0; target < target_count; target += 1) {
            test_damage_file_write(&files[target_indices[target]], files[target_indices[target]].content,
                                   random_next(&random_state) % 2 == 0);
        }
        for (uint32_t sample = 0; sample < sample_count; sample += 1) {
            test_damaged_object_read(&kept_repository, &objects[random_next(&sample_state) % object_count],
                                     &restored_counts);
        }
        is_valid = is_valid &&
                   fresh_counts.wrong_count + kept_counts.wrong_count + restored_counts.wrong_count == wrong_count_before;
        if (is_valid && round % 64 == 63) {
            // Undone means undone: a repository opened now reads everything.
            is_valid = git_repository_open(&fresh_repository, path) == GitResult::Ok &&
                       test_objects_equal(&fresh_repository, objects, object_count);
            git_repository_close(&fresh_repository);
        }
        CHECK(is_valid);
        if (!is_valid) {
            failure_count += 1;
            printf("  damaged objects: seed 0x%llx round %u: %s %s%s%s %s, %s\n", (unsigned long long)seed, round, labels[0],
                   (const char *)files[target_indices[0]].path.data + path.size, target_count == 2 ? " and " : "",
                   target_count == 2 ? labels[1] : "",
                   target_count == 2 ? (const char *)files[target_indices[1]].path.data + path.size : "",
                   is_in_place ? "in the file" : "as a new file");
        }
        arena_rewind(&test_arena, round_mark);
    }
    // Everything is as it was. The repository that saw all of it may still hold the fan-out table
    // of a damaged index file that was mended in place; a change of the pack directory ends that.
    test_git_run(&test_arena, path, ": > .git/objects/pack/changed && rm .git/objects/pack/changed");
    CHECK(test_objects_equal(&kept_repository, objects, object_count));
    git_repository_close(&kept_repository);
    CHECK(test_path_equals_git(path));
    const TestDamageCounts *all_counts[3] = {&fresh_counts, &kept_counts, &restored_counts};
    const char *count_labels[3] = {"opened after the damage", "opened before the damage", "after the damage was undone"};
    printf("  %u damages; object reads of a repository\n", round_count);
    for (uint32_t index = 0; index < 3; index += 1) {
        const uint64_t *results = all_counts[index]->result_counts;
        printf(
            "    %-28s %8llu right, %7llu Corrupt, %7llu ObjectMissing, %5llu UnsupportedFormat, %3llu TooLarge, %3llu ArenaFull, "
            "%5llu wrong headers\n",
            count_labels[index], (unsigned long long)results[(uint32_t)GitResult::Ok],
            (unsigned long long)results[(uint32_t)GitResult::Corrupt],
            (unsigned long long)results[(uint32_t)GitResult::ObjectMissing],
            (unsigned long long)results[(uint32_t)GitResult::UnsupportedFormat],
            (unsigned long long)results[(uint32_t)GitResult::TooLarge],
            (unsigned long long)results[(uint32_t)GitResult::ArenaFull],
            (unsigned long long)all_counts[index]->wrong_header_count);
    }
    printf("    files, merge base, commit and tag of HEAD: %llu right, %llu refused\n", (unsigned long long)parsed_ok_count,
           (unsigned long long)parsed_error_count);
    CHECK(fresh_counts.result_counts[(uint32_t)GitResult::Corrupt] > round_count / 4);
    // What the files held while they were damaged is not held against them once they are sound.
    CHECK(restored_counts.result_counts[(uint32_t)GitResult::Corrupt] == 0);
    CHECK(restored_counts.result_counts[(uint32_t)GitResult::ObjectMissing] == 0);
    CHECK(restored_counts.result_counts[(uint32_t)GitResult::UnsupportedFormat] == 0);
    arena_rewind(&test_arena, arena_mark);
}

int main() {
    test_arena = arena_create(4ull << 30);
    test_root = test_directory_create(&test_arena);
    test_git_environment_set(test_root);
    test_git_end_test("");

    test_loose_objects();
    test_git_end_test("test_loose_objects");
    test_packed_objects();
    test_git_end_test("test_packed_objects");
    test_many_packs();
    test_git_end_test("test_many_packs");
    test_alternates();
    test_git_end_test("test_alternates");
    test_alternates_flood();
    test_git_end_test("test_alternates_flood");
    test_sha256_objects();
    test_git_end_test("test_sha256_objects");
    test_delta_base_elsewhere();
    test_git_end_test("test_delta_base_elsewhere");
    test_hostile_packs();
    test_git_end_test("test_hostile_packs");
    test_mistyped_pack_entries();
    test_git_end_test("test_mistyped_pack_entries");
    test_delta_circles();
    test_git_end_test("test_delta_circles");
    test_delta_chain_limit();
    test_git_end_test("test_delta_chain_limit");
    test_unusable_packs();
    test_git_end_test("test_unusable_packs");
    test_coarse_pack_directory_time();
    test_git_end_test("test_coarse_pack_directory_time");
    test_stale_open_packs();
    test_git_end_test("test_stale_open_packs");
    test_loose_object_shapes();
    test_git_end_test("test_loose_object_shapes");
    test_padded_loose_stream();
    test_git_end_test("test_padded_loose_stream");
    test_limits_and_cancellation();
    test_git_end_test("test_limits_and_cancellation");
    test_tags_and_commits();
    test_git_end_test("test_tags_and_commits");
    test_tree_shapes();
    test_git_end_test("test_tree_shapes");
    test_tree_bombs();
    test_git_end_test("test_tree_bombs");
    test_tree_file_limit();
    test_git_end_test("test_tree_file_limit");
    test_merge_base_random();
    test_git_end_test("test_merge_base_random");
    test_merge_base_cases();
    test_git_end_test("test_merge_base_cases");
    test_merge_base_wide_commits();
    test_git_end_test("test_merge_base_wide_commits");
    test_little_scratch();
    test_git_end_test("test_little_scratch");
    test_reads_during_git_commands();
    test_git_end_test("test_reads_during_git_commands");
    test_partial_clones();
    test_git_end_test("test_partial_clones");
    test_large_delta_blob();
    test_git_end_test("test_large_delta_blob");
    test_more_packs_than_open();
    test_git_end_test("test_more_packs_than_open");
    test_large_history();
    test_git_end_test("test_large_history");
    test_large_tree_and_merge_base();
    test_git_end_test("test_large_tree_and_merge_base");
    test_damaged_objects();
    test_git_end_test("test_damaged_objects");

    test_directory_remove(test_root);
    arena_destroy(&test_arena);
    return test_finish("git_objects");
}
