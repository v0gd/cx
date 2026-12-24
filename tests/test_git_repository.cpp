#include <pthread.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "git/git_file.h"
#include "git/git_index.h"
#include "test_git_fixture.h"

// Every fixture lies below `test_root`; `test_arena` holds paths and oracle answers of one test.
static Arena test_arena;
static String test_root;

static void test_object_id_functions() {
    GitObjectId id = {};
    CHECK(git_object_id_is_zero(id));
    String sha1_digits = string_literal("0123456789abcdefABCDEF0123456789abcdef01");
    CHECK(git_object_id_parse(sha1_digits, GIT_SHA1_SIZE, &id));
    CHECK(!git_object_id_is_zero(id));
    CHECK(id.bytes[0] == 0x01 && id.bytes[4] == 0x89 && id.bytes[8] == 0xab && id.bytes[19] == 0x01 && id.bytes[20] == 0);
    uint8_t digits[2 * GIT_SHA256_SIZE];
    git_object_id_format(id, GIT_SHA1_SIZE, digits);
    CHECK(string_equals(String{digits, 40}, string_literal("0123456789abcdefabcdef0123456789abcdef01")));

    GitObjectId other = id;
    CHECK(git_object_id_equals(id, other));
    other.bytes[19] ^= 1;
    CHECK(!git_object_id_equals(id, other));

    CHECK(!git_object_id_parse(string_slice(sha1_digits, 0, 39), GIT_SHA1_SIZE, &id));
    CHECK(git_object_id_is_zero(id));
    CHECK(!git_object_id_parse(sha1_digits, GIT_SHA256_SIZE, &id));
    CHECK(!git_object_id_parse(string_literal("0123456789abcdefABCDEF0123456789abcdef0g"), GIT_SHA1_SIZE, &id));
    CHECK(!git_object_id_parse(string_literal(""), GIT_SHA1_SIZE, &id));
    String sha256_digits = string_literal("00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff");
    CHECK(git_object_id_parse(sha256_digits, GIT_SHA256_SIZE, &id));
    git_object_id_format(id, GIT_SHA256_SIZE, digits);
    CHECK(string_equals(String{digits, 64}, sha256_digits));
}

// A repository with one commit on the branch "main" in a new directory `name` below the test root.
static String test_repository_create(const char *name) {
    String path = test_git_path(&test_arena, test_root, name);
    test_git_run(&test_arena, test_root, "git init -q -b main '%s'", name);
    test_git_run(&test_arena, path,
                 "mkdir -p directory/deeper && echo one > one.txt && echo two > directory/deeper/two.txt");
    test_git_run(&test_arena, path, "git add . && git commit -q -m 'first commit'");
    return path;
}

static void test_open_and_head() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_git_path(&test_arena, test_root, "plain");
    test_git_run(&test_arena, test_root, "git init -q -b main plain");
    GitRepository repository;
    GitHead head;

    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(string_equals(repository.work_tree_path, path));
    CHECK(string_equals(repository.git_directory_path, test_git_path(&test_arena, path, ".git")));
    CHECK(string_equals(repository.common_directory_path, test_git_path(&test_arena, path, ".git")));
    CHECK(string_equals(repository.info_exclude_path, test_git_path(&test_arena, path, ".git/info/exclude")));
    CHECK(string_equals(repository.global_excludes_path, test_git_path(&test_arena, test_root, "xdg/git/ignore")));
    CHECK(repository.object_id_size == GIT_SHA1_SIZE);
    CHECK(!repository.is_shallow && !repository.is_partial_clone);
    CHECK(repository.object_directory_count == 1);
    CHECK(string_equals(repository.object_directory_paths[0], test_git_path(&test_arena, path, ".git/objects")));
    CHECK(repository.scratch.used_size == 0);
    CHECK(git_index_fingerprint(&repository) == 0);
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(head.is_unborn && !head.is_detached && git_object_id_is_zero(head.commit_id));
    CHECK(string_equals(head.branch_name, string_literal("main")));
    GitObjectId commit_id;
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("main"), &commit_id) == GitResult::NotFound);

    test_git_run(&test_arena, path,
                 "mkdir -p directory/deeper && echo one > one.txt && echo two > directory/deeper/two.txt");
    test_git_run(&test_arena, path, "git add . && git commit -q -m 'first commit'");
    GitObjectId first_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD");
    uint64_t fingerprint = git_index_fingerprint(&repository);
    CHECK(fingerprint != 0);
    CHECK(git_index_fingerprint(&repository) == fingerprint);
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(!head.is_unborn && !head.is_detached && git_object_id_equals(head.commit_id, first_id));
    CHECK(string_equals(head.branch_name, test_git_run(&test_arena, path, "git symbolic-ref --short HEAD")));
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("main"), &commit_id) == GitResult::Ok);
    CHECK(git_object_id_equals(commit_id, first_id));

    test_git_run(&test_arena, path, "echo three > three.txt && git add three.txt");
    CHECK(git_index_fingerprint(&repository) != fingerprint);
    // What the index reader says about the file it read is what the repository says about the file
    // at that path: a list of changed files is shown only while the two are equal.
    GitIndex index = {};
    CHECK(git_index_read(&index, test_git_path(&test_arena, path, ".git/index"), GIT_SHA1_SIZE) == GitResult::Ok);
    CHECK(index.file_fingerprint == git_index_fingerprint(&repository));
    git_index_destroy(&index);
    // Also when the file carries a time that nanoseconds in 64 bits cannot count, or just can.
    for (uint32_t extreme = 0; extreme < 2; extreme += 1) {
        struct timeval times[2] = {};
        times[0].tv_sec = extreme == 0 ? (time_t)1 << 40 : -((time_t)1 << 40);
        times[1].tv_sec = times[0].tv_sec;
        CHECK(utimes(string_to_c_string(test_git_path(&test_arena, path, ".git/index"), &test_arena), times) == 0);
        CHECK(git_index_read(&index, test_git_path(&test_arena, path, ".git/index"), GIT_SHA1_SIZE) == GitResult::Ok);
        CHECK(index.file_fingerprint == git_index_fingerprint(&repository) && index.file_fingerprint != 0);
        struct stat status;
        CHECK(stat(string_to_c_string(test_git_path(&test_arena, path, ".git/index"), &test_arena), &status) == 0);
        __int128 nanoseconds = (__int128)status.st_mtimespec.tv_sec * 1000000000 + status.st_mtimespec.tv_nsec;
        int64_t nearest = nanoseconds > INT64_MAX ? INT64_MAX : (nanoseconds < INT64_MIN ? INT64_MIN : (int64_t)nanoseconds);
        CHECK(index.file_modified_nanoseconds == nearest && (nearest > INT64_MAX / 2 || nearest < INT64_MIN / 2));
        git_index_destroy(&index);
    }
    test_git_run(&test_arena, path, "touch .git/index");
    test_git_run(&test_arena, path, "git commit -q -m second && git checkout -q --detach HEAD~1");
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(head.is_detached && !head.is_unborn && head.branch_name.size == 0);
    CHECK(git_object_id_equals(head.commit_id, first_id));
    CHECK(test_git_status(&test_arena, path, "git symbolic-ref -q HEAD") != 0);
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("main"), &commit_id) == GitResult::Ok);
    CHECK(git_object_id_equals(commit_id, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "main")));
    CHECK(repository.scratch.used_size == 0);
    git_repository_close(&repository);
    CHECK(repository.arena.memory == nullptr && repository.scratch.memory == nullptr && repository.packs.items == nullptr);
    CHECK(repository.work_tree_path.data == nullptr && repository.object_directory_count == 0);
    git_repository_close(&repository);

    // The work tree is found from every path at or below it, whether it exists or not.
    const char *inner_names[] = {"one.txt", "directory", "directory/deeper/two.txt", "directory/absent/file.txt", "absent"};
    for (uint32_t name_index = 0; name_index < 5; name_index += 1) {
        String inner_path = test_git_path(&test_arena, path, inner_names[name_index]);
        CHECK(git_repository_open(&repository, inner_path) == GitResult::Ok);
        CHECK(string_equals(repository.work_tree_path, path));
        git_repository_close(&repository);
        String work_tree_path;
        CHECK(git_work_tree_find(inner_path, &test_arena, &work_tree_path) == GitResult::Ok);
        CHECK(string_equals(work_tree_path, path));
    }

    // A symbolic link to the work tree leads to the resolved paths.
    test_git_run(&test_arena, test_root, "ln -s plain plain-link");
    CHECK(git_repository_open(&repository, test_git_path(&test_arena, test_root, "plain-link/directory")) == GitResult::Ok);
    CHECK(string_equals(repository.work_tree_path, path));
    CHECK(string_equals(repository.git_directory_path, test_git_path(&test_arena, path, ".git")));
    git_repository_close(&repository);

    Arena tiny_arena = arena_create(1);
    arena_allocate(&tiny_arena, tiny_arena.reserved_size - 2, 1);
    String work_tree_path;
    CHECK(git_work_tree_find(path, &tiny_arena, &work_tree_path) == GitResult::ArenaFull);
    CHECK(tiny_arena.used_size == tiny_arena.reserved_size - 2);
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    test_git_run(&test_arena, path, "git checkout -q main");
    CHECK(git_head_read(&repository, &tiny_arena, &head) == GitResult::ArenaFull);
    CHECK(tiny_arena.used_size == tiny_arena.reserved_size - 2);
    git_repository_close(&repository);
    arena_destroy(&tiny_arena);
    arena_rewind(&test_arena, arena_mark);
}

static void test_not_a_repository() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("for-bare");
    test_git_run(&test_arena, test_root, "git clone -q --bare for-bare bare.git && mkdir -p no-repository/inner");
    GitRepository repository;
    String work_tree_path;
    const char *names[] = {"bare.git",
                           "bare.git/refs",
                           "bare.git/absent",
                           "no-repository",
                           "no-repository/inner/absent",
                           "for-bare/.git",
                           "for-bare/.git/refs/heads",
                           "for-bare/.git/absent"};
    for (uint32_t name_index = 0; name_index < 8; name_index += 1) {
        String inner_path = test_git_path(&test_arena, test_root, names[name_index]);
        CHECK(git_repository_open(&repository, inner_path) == GitResult::NotARepository);
        git_repository_close(&repository);
        CHECK(git_work_tree_find(inner_path, &test_arena, &work_tree_path) == GitResult::NotARepository);
        CHECK(work_tree_path.size == 0);
    }
    CHECK(git_repository_open(&repository, string_literal("relative/path")) == GitResult::NotARepository);
    git_repository_close(&repository);
    CHECK(git_repository_open(&repository, string_literal("")) == GitResult::NotARepository);
    git_repository_close(&repository);
    CHECK(git_repository_open(&repository, String{(const uint8_t *)"/a\0b", 4}) == GitResult::NotARepository);
    git_repository_close(&repository);
    CHECK(git_work_tree_find(string_literal("relative"), &test_arena, &work_tree_path) == GitResult::NotARepository);

    // A repository that says it is bare, and a ".git" that is no git directory, have no work tree.
    test_git_run(&test_arena, path, "git config core.bare true");
    CHECK(git_repository_open(&repository, path) == GitResult::NotARepository);
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root,
                 "mkdir -p outer/.git && git init -q -b main outer/inner-empty && rm -rf outer/inner-empty/.git/objects");
    CHECK(git_repository_open(&repository, test_git_path(&test_arena, test_root, "outer/inner-empty")) ==
          GitResult::NotARepository);
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root, "mkdir -p file-git && echo 'no git file' > file-git/.git");
    CHECK(git_repository_open(&repository, test_git_path(&test_arena, test_root, "file-git")) == GitResult::NotARepository);
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root, "echo 'gitdir: /nowhere/at/all' > file-git/.git");
    CHECK(git_repository_open(&repository, test_git_path(&test_arena, test_root, "file-git")) == GitResult::NotARepository);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_linked_work_tree_and_submodule() {
    uint64_t arena_mark = test_arena.used_size;
    String main_path = test_repository_create("main-tree");
    test_git_run(&test_arena, main_path, "git worktree add -q -b linked-branch ../linked-tree");
    test_git_run(&test_arena, test_root,
                 "cd linked-tree && echo linked > linked.txt && git add . && git commit -q -m linked");
    String linked_path = test_git_path(&test_arena, test_root, "linked-tree");
    GitRepository repository;
    GitHead head;
    GitObjectId commit_id;

    CHECK(git_repository_open(&repository, test_git_path(&test_arena, linked_path, "directory/deeper")) == GitResult::Ok);
    CHECK(string_equals(repository.work_tree_path, linked_path));
    CHECK(string_equals(repository.git_directory_path, test_git_path(&test_arena, main_path, ".git/worktrees/linked-tree")));
    CHECK(string_equals(repository.common_directory_path, test_git_path(&test_arena, main_path, ".git")));
    CHECK(string_equals(repository.info_exclude_path, test_git_path(&test_arena, main_path, ".git/info/exclude")));
    CHECK(string_equals(repository.git_directory_path,
                        test_git_run(&test_arena, linked_path, "git rev-parse --absolute-git-dir")));
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(string_equals(head.branch_name, string_literal("linked-branch")));
    CHECK(git_object_id_equals(head.commit_id, test_git_rev_parse(&test_arena, linked_path, GIT_SHA1_SIZE, "HEAD")));
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("main"), &commit_id) == GitResult::Ok);
    CHECK(git_object_id_equals(commit_id, test_git_rev_parse(&test_arena, main_path, GIT_SHA1_SIZE, "main")));
    CHECK(!git_object_id_equals(commit_id, head.commit_id));
    CHECK(git_index_fingerprint(&repository) != 0);
    git_repository_close(&repository);
    String work_tree_path;
    CHECK(git_work_tree_find(test_git_path(&test_arena, linked_path, "linked.txt"), &test_arena, &work_tree_path) ==
          GitResult::Ok);
    CHECK(string_equals(work_tree_path, linked_path));

    // The main work tree keeps its own HEAD.
    CHECK(git_repository_open(&repository, main_path) == GitResult::Ok);
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(string_equals(head.branch_name, string_literal("main")));
    git_repository_close(&repository);

    // extensions.worktreeConfig: config.worktree of the linked work tree is read, and only there.
    test_git_run(&test_arena, main_path, "git config extensions.worktreeConfig true");
    test_git_run(&test_arena, linked_path,
                 "git config --worktree core.ignorecase true && git config core.precomposeunicode false");
    test_git_run(&test_arena, main_path, "git config --worktree core.ignorecase false");
    CHECK(git_repository_open(&repository, linked_path) == GitResult::Ok);
    CHECK(repository.is_case_insensitive && !repository.is_precomposing_unicode);
    git_repository_close(&repository);
    CHECK(git_repository_open(&repository, main_path) == GitResult::Ok);
    CHECK(!repository.is_case_insensitive);
    git_repository_close(&repository);

    String super_path = test_repository_create("super");
    test_repository_create("module-source");
    test_git_run(&test_arena, super_path, "git -c protocol.file.allow=always submodule --quiet add ../module-source module");
    test_git_run(&test_arena, super_path, "git commit -q -m 'add submodule'");
    String module_path = test_git_path(&test_arena, super_path, "module");
    CHECK(git_repository_open(&repository, test_git_path(&test_arena, module_path, "directory/deeper/two.txt")) ==
          GitResult::Ok);
    CHECK(string_equals(repository.work_tree_path, module_path));
    CHECK(string_equals(repository.git_directory_path, test_git_path(&test_arena, super_path, ".git/modules/module")));
    CHECK(string_equals(repository.common_directory_path, repository.git_directory_path));
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(git_object_id_equals(head.commit_id, test_git_rev_parse(&test_arena, module_path, GIT_SHA1_SIZE, "HEAD")));
    git_repository_close(&repository);
    CHECK(git_work_tree_find(test_git_path(&test_arena, module_path, "one.txt"), &test_arena, &work_tree_path) ==
          GitResult::Ok);
    CHECK(string_equals(work_tree_path, module_path));
    CHECK(git_work_tree_find(test_git_path(&test_arena, super_path, "one.txt"), &test_arena, &work_tree_path) ==
          GitResult::Ok);
    CHECK(string_equals(work_tree_path, super_path));

    // A bare repository has no work tree of its own, and a work tree linked to it is one like any
    // other: core.bare of the common directory is not about it, which the git program says too.
    test_git_run(&test_arena, test_root, "git clone -q --bare main-tree bare-common.git");
    String bare_path = test_git_path(&test_arena, test_root, "bare-common.git");
    test_git_run(&test_arena, bare_path, "git worktree add -q -b of-bare ../tree-of-bare main");
    String of_bare_path = test_git_path(&test_arena, test_root, "tree-of-bare");
    CHECK(string_equals(test_git_run(&test_arena, bare_path, "git config core.bare"), string_literal("true")));
    CHECK(string_equals(test_git_run(&test_arena, of_bare_path, "git rev-parse --is-bare-repository"),
                        string_literal("false")));
    CHECK(git_repository_open(&repository, bare_path) == GitResult::NotARepository);
    git_repository_close(&repository);
    CHECK(git_repository_open(&repository, test_git_path(&test_arena, of_bare_path, "directory/deeper")) == GitResult::Ok);
    CHECK(string_equals(repository.work_tree_path, of_bare_path));
    CHECK(string_equals(repository.git_directory_path, test_git_path(&test_arena, bare_path, "worktrees/tree-of-bare")));
    CHECK(string_equals(repository.common_directory_path, bare_path));
    CHECK(string_equals(repository.info_exclude_path, test_git_path(&test_arena, bare_path, "info/exclude")));
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(string_equals(head.branch_name, string_literal("of-bare")));
    CHECK(git_object_id_equals(head.commit_id, test_git_rev_parse(&test_arena, of_bare_path, GIT_SHA1_SIZE, "HEAD")));
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("linked-branch"), &commit_id) == GitResult::Ok);
    CHECK(git_object_id_equals(commit_id, test_git_rev_parse(&test_arena, bare_path, GIT_SHA1_SIZE, "linked-branch")));
    CHECK(git_index_fingerprint(&repository) != 0);
    git_repository_close(&repository);
    CHECK(git_work_tree_find(test_git_path(&test_arena, of_bare_path, "one.txt"), &test_arena, &work_tree_path) ==
          GitResult::Ok);
    CHECK(string_equals(work_tree_path, of_bare_path));

    // A linked work tree whose git directory was removed is no repository.
    test_git_run(&test_arena, main_path, "rm -rf .git/worktrees/linked-tree");
    CHECK(git_repository_open(&repository, linked_path) == GitResult::NotARepository);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static GitResult test_open_with_configuration(String path, const char *configuration, GitRepository *repository) {
    String configuration_path = test_git_path(&test_arena, path, ".git/config");
    CHECK(test_file_write(configuration_path, string_from_c_string(configuration)));
    return git_repository_open(repository, path);
}

static void test_configuration() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("configured");
    String home_ignore_path = test_git_path(&test_arena, test_root, "home-ignore");
    GitRepository repository;

    CHECK(test_open_with_configuration(path, "[core]\n\trepositoryformatversion = 0\n\tbare = false\n", &repository) ==
          GitResult::Ok);
    CHECK(!repository.is_case_insensitive && !repository.is_precomposing_unicode && !repository.is_partial_clone);
    git_repository_close(&repository);

    const char *full = "\xEF\xBB\xBF# comment\n; another\n[CORE]\r\n"
                       "\tRepositoryFormatVersion = 1 ; trailing comment\r\n"
                       "\tIgnoreCase\n"
                       "  precomposeUnicode = \"tr\"ue # quoted in part\n"
                       "\texcludesFile = ~/home-\\\nignore\n"
                       "[remote \"origin\"] url = /nowhere\n"
                       "\tpromisor = yes\n"
                       "[extensions] objectFormat = sha1\n"
                       "\tnoop = 1\n\tpreciousObjects = true\n\trelativeWorktrees = true\n\tcompatObjectFormat = sha256\n"
                       "\trefStorage = files\n";
    CHECK(test_open_with_configuration(path, full, &repository) == GitResult::Ok);
    CHECK(repository.is_case_insensitive && repository.is_precomposing_unicode && repository.is_partial_clone);
    CHECK(string_equals(repository.global_excludes_path, home_ignore_path));
    CHECK(repository.object_id_size == GIT_SHA1_SIZE);
    git_repository_close(&repository);

    CHECK(test_open_with_configuration(path,
                                       "[extensions]\n\tpartialClone = origin\n[core]\n\texcludesFile = relative/ignore\n",
                                       &repository) == GitResult::Ok);
    CHECK(repository.is_partial_clone);
    CHECK(string_equals(repository.global_excludes_path, test_git_path(&test_arena, path, "relative/ignore")));
    git_repository_close(&repository);
    CHECK(test_open_with_configuration(path, "[core]\n\texcludesFile = /absolute/ignore\n\tignorecase = 0\n", &repository) ==
          GitResult::Ok);
    CHECK(string_equals(repository.global_excludes_path, string_literal("/absolute/ignore")) &&
          !repository.is_case_insensitive);
    git_repository_close(&repository);

    // The files of the user: $XDG_CONFIG_HOME/git/config, then ~/.gitconfig, then the repository's.
    test_git_run(&test_arena, test_root,
                 "mkdir -p xdg/git && printf '[core]\\n\\tignorecase = true\\n\\tprecomposeunicode = true\\n"
                 "\\texcludesFile = /from/xdg\\n[extensions]\\n\\tobjectFormat = sha256\\n' > xdg/git/config");
    CHECK(test_open_with_configuration(path, "[core]\n\tbare = false\n", &repository) == GitResult::Ok);
    CHECK(repository.is_case_insensitive && repository.is_precomposing_unicode);
    CHECK(string_equals(repository.global_excludes_path, string_literal("/from/xdg")));
    CHECK(repository.object_id_size == GIT_SHA1_SIZE);
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root,
                 "printf '[core]\\n\\tprecomposeunicode = false\\n\\texcludesFile = ~/home-ignore\\n' > .gitconfig");
    CHECK(test_open_with_configuration(path, "[core]\n\tignorecase = false\n", &repository) == GitResult::Ok);
    CHECK(!repository.is_case_insensitive && !repository.is_precomposing_unicode);
    CHECK(string_equals(repository.global_excludes_path, home_ignore_path));
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root, "rm -f .gitconfig xdg/git/config");

    // include.path: relative to the including file, "~/" expanded, a missing file skipped, later
    // values win, and the variables that say how the repository is stored are not taken from there.
    test_git_run(
        &test_arena, test_root,
        "printf '[core]\\n\\tignorecase = true\\n[include]\\n\\tpath = nested.inc\\n' > first.inc && "
        "printf '[core]\\n\\tprecomposeunicode = true\\n\\tbare = true\\n[extensions]\\n\\tobjectFormat = sha256\\n'"
        " > nested.inc");
    CHECK(test_open_with_configuration(
              path, "[include]\n\tpath = ../../first.inc\n\tpath = absent.inc\n\tpath = ~/absent.inc\n\tpath =\n",
              &repository) == GitResult::Ok);
    CHECK(repository.is_case_insensitive && repository.is_precomposing_unicode &&
          repository.object_id_size == GIT_SHA1_SIZE);
    git_repository_close(&repository);
    CHECK(test_open_with_configuration(path, "[include]\n\tpath = ~/first.inc\n[core]\n\tignorecase = false\n",
                                       &repository) == GitResult::Ok);
    CHECK(!repository.is_case_insensitive && repository.is_precomposing_unicode);
    git_repository_close(&repository);

    // Truth values as the git program reads them: words, and integers in three bases with units.
    const char *truth_values[] = {
        "true", "YES", "oN", "false", "No", "OFF", "", "\"\"", "0", "1", "-1", "+1", "00", "010", "08", "0x10", "0X0", "0x",
        "0xg", "1k", "0K", "1m", "1G", "1t", "1kk", "1 k", "2147483647", "2147483648", "-2147483647", "-2147483648",
        "2097151k", "2097152k", "1g", "2g", "99999999999999999999", "-", "+", "1.0", "tr ue", "maybe",
        // White space that only quotes or a byte git does not take for white space keep in the value.
        "\" 1\"", "\"\\t0\"", "\"\\n 1\"", "\"1 \"", "\" true\"", "\"- 1\"",
        "\x0b"
        "1",
        "\x0c"
        "0",
        "1\x0b", "tr\x0bue", "0x7fffffff", "0x80000000", "-0x7FFFFFFF", "017777777777", "020000000000", "0x1k", "0xk",
        "1 ; comment", "\"1\"k",
        // The smallest number an int32_t holds is one, with and without a unit; the one below it is none.
        "-2147483649", "-0x80000000", "-0x80000001", "-020000000000", "-020000000001", "-2097152k", "-2097153k", "-2048m",
        "-2049m", "-2g", "-3g", "-0", "-0k"};
    uint64_t failure_count_before = test_failure_count;
    for (uint32_t index = 0; index < sizeof(truth_values) / sizeof(truth_values[0]); index += 1) {
        char text[128];
        snprintf(text, sizeof(text), "[core]\n\tignorecase = %s\n", truth_values[index]);
        GitResult result = test_open_with_configuration(path, text, &repository);
        String git_answer =
            test_git_run(&test_arena, path, "git config --type=bool --get core.ignorecase 2>/dev/null || echo refused");
        if (string_equals(git_answer, string_literal("refused"))) {
            CHECK(result == GitResult::Corrupt);
        } else {
            CHECK(result == GitResult::Ok &&
                  repository.is_case_insensitive == string_equals(git_answer, string_literal("true")));
        }
        if (test_failure_count != failure_count_before)
            printf("  core.ignorecase = %s: git says %s\n", truth_values[index], (const char *)git_answer.data);
        failure_count_before = test_failure_count;
        git_repository_close(&repository);
    }
    // Whole files: what the git program takes for a configuration file, the reader takes for one, and nothing else.
    const char *syntax_texts[] = {
        "",
        "\n\n",
        " \t\r\n",
        "# only a comment",
        "\xEF\xBB\xBF",
        "\xEF\xBB[a]\n",
        "top = 1\n[a]\n\tk = v\n",
        "[a]\n\tk = v\n[b",
        "\x0b[a]\n\tk = v\n",
        "[a]\x0c\n\tk = v\n",
        "[a\x0b\"b\"]\n\tk = v\n",
        "[a \x0b\"b\"]\n\tk = v\n",
        "[a]\n\tk\x0b= v\n",
        "[a]\n\tk = v\x0b\n",
        "[a]\n\tk = \\\x0b\n",
        "[a]\rk = v\r",
        "[a.b.C]\n\tk = v\n",
        "[a.]\n\tk = v\n",
        "[.a]\n\tk = v\n",
        "[a b]\n",
        "[a \"b\\\"c\\d\"]\n\tk\n",
        "[a \"b\"] k = v\n",
        "[a \"b\" ]\n",
        "[a\t\"b\"]\n",
        "[a \"\"]\n\tk = v\n",
        "[ \"b\"]\n\tk = v\n",
        "[-a]\n\tk-1 = v\n",
        "[a]\n\tk_1 = v\n",
        "[a]\n\tk = \"x\ny\"\n",
        "[a]\n\tk = x\\\n",
        "[a]\n\tk = x\\",
        "[a]\n\tk = v ; c \" open\n",
        "[a]\n\tk = \"a;b\" # c\n",
        "[a]\n\tk=\n\tl\n",
        "[a] [b] k = v\n",
        "[a]]\n",
        "[a]\n\tk = \"v\"x\"\n",
        "[a]\n\tk = v\\q\n",
        "[a]\n\tk = v\\\r\nw\n",
        "[a]\n\tk = \"v\\\nw\"\n",
        "[a]\n\tk v\n",
        "[a]\n\tk\n=v\n",
        "[a]k=v;[b]\n",
        "[a]\n\tk = \\t\\b\\n\\\\\\\"\n",
    };
    for (uint32_t index = 0; index < sizeof(syntax_texts) / sizeof(syntax_texts[0]); index += 1) {
        GitResult result = test_open_with_configuration(path, syntax_texts[index], &repository);
        bool is_accepted_by_git = test_git_status(&test_arena, path, "git config --list >/dev/null") == 0;
        CHECK(result == (is_accepted_by_git ? GitResult::Ok : GitResult::Corrupt));
        if (test_failure_count != failure_count_before)
            printf("  configuration file %u: git %s it\n", index, is_accepted_by_git ? "reads" : "refuses");
        failure_count_before = test_failure_count;
        CHECK(repository.scratch.used_size == 0);
        git_repository_close(&repository);
    }
    CHECK(test_open_with_configuration(path, "[core]\n\trepositoryformatversion = +0x1\n", &repository) == GitResult::Ok);
    git_repository_close(&repository);
    CHECK(test_open_with_configuration(path, "[core]\n\trepositoryformatversion = 1k\n", &repository) ==
          GitResult::UnsupportedFormat);
    git_repository_close(&repository);

    const char *corrupt[] = {"[core\n",
                             "[core]\n\tignorecase = maybe\n",
                             "[core]\n\t= value\n",
                             "[core]\n\tkey = \"open\n",
                             "[core]\n\tkey = bad\\escape\n",
                             "[core]\n\trepositoryformatversion = one\n",
                             "[]\n",
                             "[core \"sub]\n",
                             "no section = 1\n[core]\n\t1key = 2\n",
                             "[core]\n\tbare = perhaps\n"};
    for (uint32_t index = 0; index < 10; index += 1) {
        CHECK(test_open_with_configuration(path, corrupt[index], &repository) == GitResult::Corrupt);
        CHECK(repository.scratch.used_size == 0);
        git_repository_close(&repository);
    }
    arena_rewind(&test_arena, arena_mark);
}

// Configuration files that include themselves: once per file, which ends at the depth limit, and
// three times per file, which would be 3^10 files and ends at the limit of files.
static void test_configuration_include_loops() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("include-loops");
    GitRepository repository;
    test_git_run(&test_arena, test_root,
                 "printf '[include]\\n\\tpath = cycle.inc\\n[core]\\n\\tignorecase = true\\n' > cycle.inc");
    CHECK(test_open_with_configuration(path, "[include]\n\tpath = ../../cycle.inc\n", &repository) == GitResult::Ok);
    CHECK(repository.is_case_insensitive);
    git_repository_close(&repository);
    test_git_run(&test_arena, test_root,
                 "printf '[include]\\n\\tpath = bomb.inc\\n\\tpath = bomb.inc\\n\\tpath = bomb.inc\\n' > bomb.inc");
    CHECK(test_open_with_configuration(path, "[include]\n\tpath = ../../bomb.inc\n", &repository) ==
          GitResult::LimitExceeded);
    CHECK(repository.scratch.used_size == 0);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

struct TestUnsupportedCase {
    const char *configuration;
    GitResult result;
    const char *reason;
};

static void test_unsupported_formats() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("unsupported");
    TestUnsupportedCase cases[] = {
        {"[core]\n\trepositoryformatversion = 2\n", GitResult::UnsupportedFormat, "repository format version 2"},
        {"[core]\n\trepositoryformatversion = 1\n[extensions]\n\tobjectFormat = sha512\n", GitResult::UnsupportedFormat,
         "object format sha512"},
        {"[core]\n\trepositoryformatversion = 1\n[extensions]\n\trefStorage = reftable\n", GitResult::UnsupportedFormat,
         "reftable refs"},
        {"[core]\n\trepositoryformatversion = 1\n[extensions]\n\trefStorage = other\n", GitResult::UnsupportedFormat,
         "ref storage other"},
        {"[core]\n\trepositoryformatversion = 1\n[extensions]\n\tfutureThing = 1\n", GitResult::UnsupportedFormat,
         "extension futureThing"},
        {"[core]\n\trepositoryformatversion = 0\n[extensions]\n\tfutureThing = 1\n", GitResult::Ok, ""},
        {"[extensions]\n\tfutureThing = 1\n\tnoop\n", GitResult::Ok, ""},
        {"[core]\n\trepositoryformatversion = 1\n[extensions]\n\tnoop = 1\n\tobjectformat = sha1\n", GitResult::Ok, ""},
        {"[core]\n\trepositoryformatversion = 1\n[extensions]\n\tobjectFormat = sha512\n\tobjectFormat = sha1\n",
         GitResult::Ok, ""},
        {"[core]\n\trepositoryformatversion = 1\n[extensions]\n\tweird\x01name-that-is-very-long-and-goes-on-and-on-and-on-and-on-and-on-"
         "and-on-and-on-and-on-and-on-and-on-and-on = 1\n",
         GitResult::Corrupt, ""},
    };
    GitRepository repository;
    for (uint32_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index += 1) {
        GitResult result = test_open_with_configuration(path, cases[index].configuration, &repository);
        CHECK(result == cases[index].result);
        CHECK(string_equals(repository.unsupported_reason, string_from_c_string(cases[index].reason)));
        if (result != cases[index].result ||
            !string_equals(repository.unsupported_reason, string_from_c_string(cases[index].reason))) {
            printf("  case %u: result %u, reason '%.*s'\n", index, (uint32_t)result, (int)repository.unsupported_reason.size,
                   (const char *)repository.unsupported_reason.data);
        }
        git_repository_close(&repository);
    }
    arena_rewind(&test_arena, arena_mark);
}

struct TestRef {
    String full_name;
    GitObjectId commit_id;
};

// The refs git_refs_list must return: what `git for-each-ref` prints for branches and tags, without
// the symbolic HEAD of a remote and without refs that `git rev-parse <ref>^{commit}` refuses.
static void test_refs_read_oracle(String path, uint32_t object_id_size, TestRef **refs, uint32_t *ref_count) {
    String names =
        test_git_run(&test_arena, path, "git for-each-ref --format='%%(refname)' refs/heads refs/remotes refs/tags");
    uint64_t line_count = 1;
    for (uint64_t offset = 0; offset < names.size; offset += 1) line_count += names.data[offset] == '\n';
    TestRef *items = arena_allocate_array<TestRef>(&test_arena, line_count);
    uint32_t count = 0;
    uint64_t offset = 0;
    while (offset < names.size) {
        uint64_t line_end_offset = string_find_byte(names, '\n', offset);
        if (line_end_offset == INVALID_OFFSET) line_end_offset = names.size;
        String name = string_slice(names, offset, line_end_offset);
        offset = line_end_offset + 1;
        if (string_starts_with(name, string_literal("refs/remotes/")) && string_ends_with(name, string_literal("/HEAD")))
            continue;
        String digits = {};
        Arena command_arena = arena_create(1 << 16);
        StringBuilder command = string_builder_create(4096, &command_arena);
        string_builder_append(&command, string_literal("git rev-parse -q --verify '"));
        string_builder_append(&command, name);
        string_builder_append(&command, string_literal("^{commit}'"));
        int32_t status = test_git_command_run(&test_arena, path, string_builder_string(&command), 256, &digits);
        arena_destroy(&command_arena);
        if (status != 0) continue;
        items[count].full_name = name;
        items[count].commit_id = test_git_id(string_trim(digits), object_id_size);
        count += 1;
    }
    *refs = items;
    *ref_count = count;
}

static String test_ref_kind_prefix(GitRefKind kind) {
    if (kind == GitRefKind::LocalBranch) return string_literal("refs/heads/");
    if (kind == GitRefKind::RemoteBranch) return string_literal("refs/remotes/");
    return string_literal("refs/tags/");
}

// Compares git_refs_list and git_ref_read of `repository` with the oracle. False when they differ.
static bool test_refs_equal_oracle(GitRepository *repository, const TestRef *oracle_refs, uint32_t oracle_count) {
    uint64_t arena_mark = test_arena.used_size;
    GitRef *refs = nullptr;
    uint32_t ref_count = 0;
    bool is_equal =
        git_refs_list(repository, &test_arena, &refs, &ref_count, nullptr) == GitResult::Ok && ref_count == oracle_count;
    is_equal = is_equal && repository->scratch.used_size == 0;
    for (uint32_t ref_index = 0; ref_index < ref_count && is_equal; ref_index += 1) {
        String prefix = test_ref_kind_prefix(refs[ref_index].kind);
        String full_name = oracle_refs[ref_index].full_name;
        is_equal = string_starts_with(full_name, prefix) &&
                   string_equals(string_slice(full_name, prefix.size, full_name.size), refs[ref_index].name) &&
                   git_object_id_equals(refs[ref_index].commit_id, oracle_refs[ref_index].commit_id);
        GitObjectId commit_id;
        is_equal = is_equal &&
                   git_ref_read(repository, refs[ref_index].kind, refs[ref_index].name, &commit_id) == GitResult::Ok &&
                   git_object_id_equals(commit_id, oracle_refs[ref_index].commit_id);
        is_equal = is_equal && repository->scratch.used_size == 0;
        if (!is_equal) {
            printf("  ref %u differs: oracle %.*s, reader %.*s\n", ref_index, (int)full_name.size,
                   (const char *)full_name.data, (int)refs[ref_index].name.size, (const char *)refs[ref_index].name.data);
        }
    }
    arena_rewind(&test_arena, arena_mark);
    return is_equal;
}

static bool test_refs_match_git(GitRepository *repository) {
    uint64_t arena_mark = test_arena.used_size;
    TestRef *oracle_refs = nullptr;
    uint32_t oracle_count = 0;
    test_refs_read_oracle(repository->work_tree_path, repository->object_id_size, &oracle_refs, &oracle_count);
    bool is_equal = test_refs_equal_oracle(repository, oracle_refs, oracle_count);
    arena_rewind(&test_arena, arena_mark);
    return is_equal;
}

static void test_refs() {
    uint64_t arena_mark = test_arena.used_size;
    String origin_path = test_repository_create("refs-origin");
    test_git_run(&test_arena, origin_path, "git branch other && git branch release/1.x && git tag from-origin");
    test_git_run(&test_arena, test_root, "git clone -q refs-origin refs");
    String path = test_git_path(&test_arena, test_root, "refs");
    test_git_run(&test_arena, path,
                 "echo 2 > two.txt && git add . && git commit -q -m second && git branch feature/deep/name HEAD~1");
    test_git_run(
        &test_arena, path,
        "git branch topic && git branch 'caf\xC3\xA9' && git tag light HEAD~1 && git tag -a -m annotated v1.0 HEAD");
    test_git_run(&test_arena, path,
                 "git tag -a -m nested tag-of-tag v1.0 && git tag -a -m 'third level' tag-of-tag-of-tag tag-of-tag");
    test_git_run(&test_arena, path, "git tag -a -m tree tree-tag 'HEAD^{tree}' && git tag blob-tag HEAD:one.txt");
    test_git_run(&test_arena, path, "git symbolic-ref refs/heads/alias refs/heads/topic");
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(test_refs_match_git(&repository));

    // The same value keeps answering while git packs, moves and removes refs.
    test_git_run(&test_arena, path, "git pack-refs --all");
    CHECK(test_refs_match_git(&repository));
    CHECK(repository.packed_refs.size > 0);
    test_git_run(
        &test_arena, path,
        "echo 3 > three.txt && git add . && git commit -q -m third && git branch newer && git tag -a -m later v2.0");
    CHECK(test_refs_match_git(&repository));
    test_git_run(&test_arena, path,
                 "git branch -q -D topic && git tag -d light >/dev/null && git update-ref refs/heads/other HEAD");
    CHECK(test_refs_match_git(&repository));
    test_git_run(&test_arena, path, "git pack-refs --all && git gc -q");
    CHECK(test_refs_match_git(&repository));
    GitObjectId commit_id;
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("topic"), &commit_id) == GitResult::NotFound);
    CHECK(git_ref_read(&repository, GitRefKind::Tag, string_literal("tree-tag"), &commit_id) == GitResult::NotFound);
    CHECK(git_ref_read(&repository, GitRefKind::Tag, string_literal("blob-tag"), &commit_id) == GitResult::NotFound);
    CHECK(git_ref_read(&repository, GitRefKind::Tag, string_literal("main"), &commit_id) == GitResult::NotFound);
    CHECK(git_ref_read(&repository, GitRefKind::RemoteBranch, string_literal("origin/HEAD"), &commit_id) == GitResult::Ok);
    CHECK(git_object_id_equals(commit_id, test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "origin/main")));
    const char *invalid_names[] = {"",     "a..b",  "main.lock", "../../HEAD", "../heads/main", "a b",  "/main",
                                   "a//b", "main/", ".hidden",   "a/.b",       "a~1",           "a^",   "a:b",
                                   "a?",   "a*",    "a[",        "a\\b",       "main.",         "a@{b", "a\x7f",
                                   "a\nb"};
    for (uint32_t index = 0; index < sizeof(invalid_names) / sizeof(invalid_names[0]); index += 1) {
        CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_from_c_string(invalid_names[index]), &commit_id) ==
              GitResult::NotFound);
    }
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, String{(const uint8_t *)"ma\0in", 5}, &commit_id) ==
          GitResult::NotFound);
    uint8_t long_name[5000];
    memset(long_name, 'a', sizeof(long_name));
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, String{long_name, sizeof(long_name)}, &commit_id) ==
          GitResult::NotFound);

    // Refs that cannot be read or lead nowhere are left out, and so are lock files.
    TestRef *oracle_refs = nullptr;
    uint32_t oracle_count = 0;
    test_refs_read_oracle(path, GIT_SHA1_SIZE, &oracle_refs, &oracle_count);
    CHECK(oracle_count == 13);
    test_git_run(
        &test_arena, path,
        "git rev-parse newer > .git/refs/heads/held.lock && echo garbage > .git/refs/heads/garbage && "
        "echo 0123456789012345678901234567890123456789 > .git/refs/tags/absent && "
        "mkdir -p .git/refs/heads/empty-directory .git/refs/heads/.hidden && : > .git/refs/heads/empty && "
        "git rev-parse newer > '.git/refs/heads/bad name' && echo 'ref: refs/heads/nowhere' > .git/refs/heads/dangling");
    CHECK(test_refs_equal_oracle(&repository, oracle_refs, oracle_count));
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("garbage"), &commit_id) == GitResult::Corrupt);
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("empty"), &commit_id) == GitResult::Corrupt);
    CHECK(git_ref_read(&repository, GitRefKind::Tag, string_literal("absent"), &commit_id) == GitResult::ObjectMissing);
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("dangling"), &commit_id) == GitResult::NotFound);
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("empty-directory"), &commit_id) ==
          GitResult::NotFound);

    // Symbolic refs are followed five links deep; a longer chain and a circle are refused.
    test_git_run(&test_arena, path,
                 "cd .git/refs/heads && echo 'ref: refs/heads/main' > s5 && echo 'ref: refs/heads/s5' > s4 && "
                 "echo 'ref: refs/heads/s4' > s3 && echo 'ref: refs/heads/s3' > s2 && echo 'ref:refs/heads/s2  ' > s1 && "
                 "echo 'ref: refs/heads/s1' > s0 && echo 'ref: refs/heads/circle' > circle && ln -s refs/heads/main linked");
    GitObjectId main_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "main");
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("s1"), &commit_id) == GitResult::Ok);
    CHECK(git_object_id_equals(commit_id, main_id));
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("s0"), &commit_id) == GitResult::Corrupt);
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("circle"), &commit_id) == GitResult::Corrupt);
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("linked"), &commit_id) == GitResult::Ok);
    CHECK(git_object_id_equals(commit_id, main_id));
    GitHead head;
    test_git_run(&test_arena, path, "echo 'ref: refs/heads/s2' > .git/HEAD");
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(string_equals(head.branch_name, string_literal("s2")) && git_object_id_equals(head.commit_id, main_id));
    test_git_run(&test_arena, path, "echo 'ref: refs/heads/s1' > .git/HEAD");
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Corrupt);
    test_git_run(&test_arena, path, "rm .git/HEAD && ln -s refs/heads/main .git/HEAD");
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(string_equals(head.branch_name, string_literal("main")) && git_object_id_equals(head.commit_id, main_id));
    test_git_run(&test_arena, path, "rm .git/HEAD && echo 'ref: refs/remotes/origin/other' > .git/HEAD");
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(string_equals(head.branch_name, string_literal("refs/remotes/origin/other")) && !head.is_unborn);
    const char *bad_heads[] = {"",
                               "ref: ",
                               "ref: ../outside",
                               "ref: refs/heads/a..b",
                               "0123",
                               "ref: HEAD",
                               "zz23456789012345678901234567890123456789"};
    for (uint32_t index = 0; index < sizeof(bad_heads) / sizeof(bad_heads[0]); index += 1) {
        CHECK(test_file_write(test_git_path(&test_arena, path, ".git/HEAD"), string_from_c_string(bad_heads[index])));
        CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Corrupt);
    }
    test_git_run(&test_arena, path, "rm .git/HEAD");
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::NotFound);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_path_precompose() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("precompose");
    test_git_run(&test_arena, path, "git config core.precomposeunicode true");
    // "é" and "ü" as a letter followed by a combining mark, which is how the file is named on disk.
    String decomposed_name = string_literal("caf\x65\xCC\x81-\x75\xCC\x88"
                                            "ber.txt");
    String precomposed_name = string_literal("caf\xC3\xA9-\xC3\xBC"
                                             "ber.txt");
    CHECK(test_file_write(path_join(path, decomposed_name, &test_arena), string_literal("content\n")));
    test_git_run(&test_arena, path, "git add . && git commit -q -m names");
    String listed = test_git_run(&test_arena, path, "git -c core.quotepath=false ls-files -- 'caf*'");
    CHECK(string_equals(listed, precomposed_name));

    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(repository.is_precomposing_unicode);
    String result = {};
    uint64_t used_size = test_arena.used_size;
    CHECK(git_path_precompose(&repository, decomposed_name, &test_arena, &result));
    CHECK(string_equals(result, listed) && result.data != decomposed_name.data);
    used_size = test_arena.used_size;
    CHECK(git_path_precompose(&repository, precomposed_name, &test_arena, &result));
    CHECK(result.data == precomposed_name.data && test_arena.used_size == used_size);
    String ascii = string_literal("directory/plain.txt");
    CHECK(git_path_precompose(&repository, ascii, &test_arena, &result));
    CHECK(result.data == ascii.data && test_arena.used_size == used_size);
    String invalid = string_literal("bad\xFF\x65\xCC\x81");
    CHECK(git_path_precompose(&repository, invalid, &test_arena, &result));
    CHECK(result.data == invalid.data && test_arena.used_size == used_size);
    String truncated = string_literal("cut\x65\xCC");
    CHECK(git_path_precompose(&repository, truncated, &test_arena, &result));
    CHECK(result.data == truncated.data && test_arena.used_size == used_size);
    CHECK(git_path_precompose(&repository, String{}, &test_arena, &result));
    CHECK(result.size == 0);

    // A path longer than any buffer on the stack, with marks to compose all along.
    uint64_t unit_count = 3000;
    uint8_t *long_decomposed = arena_allocate(&test_arena, unit_count * 4, 1);
    uint8_t *long_precomposed = arena_allocate(&test_arena, unit_count * 3, 1);
    for (uint64_t unit_index = 0; unit_index < unit_count; unit_index += 1) {
        memcpy(long_decomposed + unit_index * 4, "\x65\xCC\x81/", 4);
        memcpy(long_precomposed + unit_index * 3, "\xC3\xA9/", 3);
    }
    CHECK(git_path_precompose(&repository, String{long_decomposed, unit_count * 4}, &test_arena, &result));
    CHECK(string_equals(result, String{long_precomposed, unit_count * 3}));

    Arena tiny_arena = arena_create(1);
    arena_allocate(&tiny_arena, tiny_arena.reserved_size - 2, 1);
    CHECK(!git_path_precompose(&repository, decomposed_name, &tiny_arena, &result));
    CHECK(tiny_arena.used_size == tiny_arena.reserved_size - 2);
    CHECK(!git_path_precompose(&repository, String{long_decomposed, unit_count * 4}, &tiny_arena, &result));
    CHECK(tiny_arena.used_size == tiny_arena.reserved_size - 2);
    CHECK(git_path_precompose(&repository, ascii, &tiny_arena, &result));
    arena_destroy(&tiny_arena);
    git_repository_close(&repository);

    test_git_run(&test_arena, path, "git config core.precomposeunicode false");
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(!repository.is_precomposing_unicode);
    CHECK(git_path_precompose(&repository, decomposed_name, &test_arena, &result));
    CHECK(result.data == decomposed_name.data);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_clone_flags_and_sha256() {
    uint64_t arena_mark = test_arena.used_size;
    String source_path = test_repository_create("clone-source");
    test_git_run(&test_arena, source_path,
                 "echo 2 > two.txt && git add . && git commit -q -m second && git config uploadpack.allowFilter true");
    test_git_run(&test_arena, test_root, "git clone -q --depth 1 'file://%s' shallow-clone", (const char *)source_path.data);
    test_git_run(&test_arena, test_root, "git clone -q --filter=blob:none --no-checkout 'file://%s' partial-clone",
                 (const char *)source_path.data);
    GitRepository repository;
    GitHead head;
    CHECK(git_repository_open(&repository, test_git_path(&test_arena, test_root, "shallow-clone")) == GitResult::Ok);
    CHECK(repository.is_shallow && !repository.is_partial_clone);
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    CHECK(git_object_id_equals(head.commit_id, test_git_rev_parse(&test_arena, source_path, GIT_SHA1_SIZE, "HEAD")));
    git_repository_close(&repository);
    CHECK(git_repository_open(&repository, test_git_path(&test_arena, test_root, "partial-clone")) == GitResult::Ok);
    CHECK(!repository.is_shallow && repository.is_partial_clone);
    git_repository_close(&repository);

    test_git_run(&test_arena, test_root, "git init -q -b main --object-format=sha256 sha256");
    String path = test_git_path(&test_arena, test_root, "sha256");
    test_git_run(
        &test_arena, path,
        "echo one > one.txt && git add . && git commit -q -m first && git tag -a -m tag annotated && git branch side");
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    CHECK(repository.object_id_size == GIT_SHA256_SIZE);
    CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
    GitObjectId head_id = test_git_rev_parse(&test_arena, path, GIT_SHA256_SIZE, "HEAD");
    CHECK(git_object_id_equals(head.commit_id, head_id) && head.commit_id.bytes[31] == head_id.bytes[31]);
    CHECK(test_refs_match_git(&repository));
    test_git_run(&test_arena, path, "git pack-refs --all && git gc -q");
    CHECK(test_refs_match_git(&repository));
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static const TestRef *test_refs_find(const TestRef *refs, uint32_t ref_count, GitRefKind kind, String name) {
    String prefix = test_ref_kind_prefix(kind);
    for (uint32_t ref_index = 0; ref_index < ref_count; ref_index += 1) {
        String full_name = refs[ref_index].full_name;
        if (string_starts_with(full_name, prefix) &&
            string_equals(string_slice(full_name, prefix.size, full_name.size), name)) {
            return &refs[ref_index];
        }
    }
    return nullptr;
}

// What must hold for a list of refs read while `damaged_name` (a file below .git) was damaged:
// it is in order, every commit it names is one the fixture has, and every ref the damage cannot
// have touched is there with the commit the oracle gives.
static bool test_refs_survive_damage(const GitRef *refs, uint32_t ref_count, const TestRef *oracle_refs,
                                     uint32_t oracle_count, String damaged_name) {
    bool is_packed_refs_damaged = string_equals(damaged_name, string_literal("packed-refs"));
    bool is_valid = true;
    for (uint32_t ref_index = 0; ref_index < ref_count; ref_index += 1) {
        if (ref_index > 0) {
            bool is_ascending = refs[ref_index - 1].kind < refs[ref_index].kind ||
                                (refs[ref_index - 1].kind == refs[ref_index].kind &&
                                 string_compare(refs[ref_index - 1].name, refs[ref_index].name) < 0);
            is_valid = is_valid && is_ascending;
        }
        bool is_known_commit = false;
        for (uint32_t oracle_index = 0; oracle_index < oracle_count && !is_known_commit; oracle_index += 1) {
            is_known_commit = git_object_id_equals(oracle_refs[oracle_index].commit_id, refs[ref_index].commit_id);
        }
        is_valid = is_valid && is_known_commit;
        const TestRef *oracle_ref = test_refs_find(oracle_refs, oracle_count, refs[ref_index].kind, refs[ref_index].name);
        if (!is_packed_refs_damaged) {
            is_valid = is_valid && oracle_ref != nullptr &&
                       (string_equals(oracle_ref->full_name, damaged_name) ||
                        git_object_id_equals(oracle_ref->commit_id, refs[ref_index].commit_id));
        }
    }
    for (uint32_t oracle_index = 0; oracle_index < oracle_count; oracle_index += 1) {
        String full_name = oracle_refs[oracle_index].full_name;
        bool is_loose =
            string_ends_with(full_name, string_literal("/main")) || string_ends_with(full_name, string_literal("/loose"));
        if (string_equals(full_name, damaged_name) || (is_packed_refs_damaged && !is_loose)) continue;
        bool is_found = false;
        for (uint32_t ref_index = 0; ref_index < ref_count && !is_found; ref_index += 1) {
            String prefix = test_ref_kind_prefix(refs[ref_index].kind);
            is_found = string_starts_with(full_name, prefix) &&
                       string_equals(string_slice(full_name, prefix.size, full_name.size), refs[ref_index].name) &&
                       git_object_id_equals(oracle_refs[oracle_index].commit_id, refs[ref_index].commit_id);
        }
        is_valid = is_valid && is_found;
    }
    return is_valid;
}

static void test_damaged_ref_files() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("damaged-refs");
    test_git_run(&test_arena, path,
                 "git branch packed-1 && git branch packed/2 && git tag -a -m one tag-1 && git tag light-1");
    test_git_run(
        &test_arena, path,
        "echo 2 > two.txt && git add . && git commit -q -m second && git tag -a -m two tag-2 && git branch packed-3");
    test_git_run(&test_arena, path,
                 "git pack-refs --all && echo 3 > three.txt && git add . && git commit -q -m third && git branch loose");
    TestRef *oracle_refs = nullptr;
    uint32_t oracle_count = 0;
    test_refs_read_oracle(path, GIT_SHA1_SIZE, &oracle_refs, &oracle_count);
    CHECK(oracle_count == 8);
    GitObjectId head_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD");

    const char *file_names[] = {"HEAD", "packed-refs", "config", "refs/heads/main", "refs/heads/loose"};
    GitRepository kept_repository;
    CHECK(git_repository_open(&kept_repository, path) == GitResult::Ok);
    uint64_t round_count = test_git_scale(3000, 300);
    uint64_t seed = 0x5eed0001;
    uint64_t failure_count = 0;
    uint64_t ok_list_count = 0;
    for (uint64_t round = 0; round < round_count && failure_count < 5; round += 1) {
        uint64_t round_mark = test_arena.used_size;
        uint64_t random_state = seed + round;
        String file_name = string_from_c_string(file_names[random_next(&random_state) % 5]);
        String file_path = path_join(test_git_path(&test_arena, path, ".git"), file_name, &test_arena);
        String pristine;
        test_file_read(file_path, &test_arena, &pristine);
        ASSERT(pristine.data != nullptr);
        const char *label = "removed";
        if (random_next(&random_state) % 8 == 0) {
            unlink((const char *)file_path.data);
        } else {
            String damaged = test_damage_apply(pristine, &random_state, &test_arena, &label);
            ASSERT(test_file_write(file_path, damaged));
        }

        bool is_round_valid = true;
        for (uint32_t pass = 0; pass < 2; pass += 1) {
            GitRepository fresh_repository;
            GitRepository *repository = &kept_repository;
            if (pass == 1) {
                repository = &fresh_repository;
                GitResult open_result = git_repository_open(repository, path);
                if (open_result != GitResult::Ok) {
                    // Only what configures the repository or marks it as one can keep it from opening.
                    is_round_valid = is_round_valid && (string_equals(file_name, string_literal("config")) ||
                                                        string_equals(file_name, string_literal("HEAD")));
                    git_repository_close(repository);
                    continue;
                }
            }
            GitHead head;
            GitResult head_result = git_head_read(repository, &test_arena, &head);
            if (head_result == GitResult::Ok && !string_equals(file_name, string_literal("HEAD")) &&
                !string_equals(file_name, string_literal("refs/heads/main"))) {
                is_round_valid = is_round_valid && git_object_id_equals(head.commit_id, head_id) &&
                                 string_equals(head.branch_name, string_literal("main"));
            }
            GitRef *refs = nullptr;
            uint32_t ref_count = 0;
            GitResult list_result = git_refs_list(repository, &test_arena, &refs, &ref_count, nullptr);
            if (list_result == GitResult::Ok) {
                ok_list_count += 1;
                is_round_valid =
                    is_round_valid && test_refs_survive_damage(refs, ref_count, oracle_refs, oracle_count, file_name);
            } else {
                is_round_valid = is_round_valid && string_equals(file_name, string_literal("packed-refs"));
            }
            for (uint32_t oracle_index = 0; oracle_index < oracle_count; oracle_index += 1) {
                String full_name = oracle_refs[oracle_index].full_name;
                GitRefKind kind =
                    string_starts_with(full_name, string_literal("refs/heads/")) ? GitRefKind::LocalBranch : GitRefKind::Tag;
                String name = string_slice(full_name, test_ref_kind_prefix(kind).size, full_name.size);
                GitObjectId commit_id;
                GitResult read_result = git_ref_read(repository, kind, name, &commit_id);
                bool is_touched =
                    string_equals(file_name, full_name) || string_equals(file_name, string_literal("packed-refs"));
                if (read_result == GitResult::Ok && !is_touched) {
                    is_round_valid = is_round_valid && git_object_id_equals(commit_id, oracle_refs[oracle_index].commit_id);
                }
                if (read_result != GitResult::Ok) is_round_valid = is_round_valid && is_touched;
            }
            is_round_valid = is_round_valid && repository->scratch.used_size == 0;
            if (pass == 1) git_repository_close(repository);
        }
        ASSERT(test_file_write(file_path, pristine));
        CHECK(is_round_valid);
        if (!is_round_valid) {
            failure_count += 1;
            printf("  damaged ref files: seed 0x%llx round %llu: %s %s\n", (unsigned long long)seed,
                   (unsigned long long)round, (const char *)file_name.data, label);
        }
        arena_rewind(&test_arena, round_mark);
    }
    CHECK(ok_list_count > round_count);
    CHECK(test_refs_equal_oracle(&kept_repository, oracle_refs, oracle_count));
    git_repository_close(&kept_repository);
    arena_rewind(&test_arena, arena_mark);
}

// Writes a packed-refs file of `ref_count` branches "b<number>" that all name `commit_id`, in
// descending order of their names when `is_descending`, which a file without a header may be.
static void test_packed_refs_write(String path, GitObjectId commit_id, uint32_t ref_count, bool is_descending) {
    uint64_t arena_mark = test_arena.used_size;
    StringBuilder text = string_builder_create((uint64_t)ref_count * 64 + 128, &test_arena);
    uint8_t digits[2 * GIT_SHA1_SIZE];
    git_object_id_format(commit_id, GIT_SHA1_SIZE, digits);
    if (!is_descending) string_builder_append(&text, string_literal("# pack-refs with: peeled fully-peeled sorted \n"));
    for (uint32_t ref_index = 0; ref_index < ref_count; ref_index += 1) {
        string_builder_append(&text, String{digits, sizeof(digits)});
        string_builder_append(&text, string_literal(" refs/heads/b"));
        string_builder_append_hexadecimal(&text, is_descending ? ref_count - 1 - ref_index : ref_index, 8);
        string_builder_append_byte(&text, '\n');
    }
    CHECK(!text.is_truncated);
    CHECK(test_file_write(test_git_path(&test_arena, path, ".git/packed-refs"), string_builder_string(&text)));
    arena_rewind(&test_arena, arena_mark);
}

static void test_packed_refs_shapes() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("packed-shapes");
    GitObjectId commit_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD");
    test_git_run(&test_arena, path, "git checkout -q --detach && git branch -q -D main");
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitRef *refs = nullptr;
    uint32_t ref_count = 0;

    // Not in order and without a header: git sorts such a file, and so does the reader.
    test_packed_refs_write(path, commit_id, 40, true);
    CHECK(test_refs_match_git(&repository));
    GitObjectId read_id;
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("b00000000"), &read_id) == GitResult::Ok);
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("b00000027"), &read_id) == GitResult::Ok);
    CHECK(git_object_id_equals(read_id, commit_id));
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("b00000028"), &read_id) == GitResult::NotFound);
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("b0000002"), &read_id) == GitResult::NotFound);
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("a"), &read_id) == GitResult::NotFound);
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("c"), &read_id) == GitResult::NotFound);

    const char *corrupt_files[] = {"garbage\n", "0123 refs/heads/short\n", "^0123456789012345678901234567890123456789\n",
                                   "0123456789012345678901234567890123456789\n",
                                   "0123456789012345678901234567890123456789 refs/heads/a\n^zz\n"};
    for (uint32_t index = 0; index < 5; index += 1) {
        CHECK(test_file_write(test_git_path(&test_arena, path, ".git/packed-refs"),
                              string_from_c_string(corrupt_files[index])));
        CHECK(git_refs_list(&repository, &test_arena, &refs, &ref_count, nullptr) == GitResult::Corrupt);
        CHECK(refs == nullptr && ref_count == 0 && repository.scratch.used_size == 0);
        CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("a"), &read_id) == GitResult::Corrupt);
    }
    // Names that are no ref names are left out; the refs around them stay.
    Arena text_arena = arena_create(1 << 16);
    StringBuilder text = string_builder_create(4096, &text_arena);
    uint8_t digits[2 * GIT_SHA1_SIZE];
    git_object_id_format(commit_id, GIT_SHA1_SIZE, digits);
    const char *names[] = {"refs/heads/../../escape", "refs/heads/good", "outside/refs", "refs/heads/a b",
                           "refs/tags/also-good"};
    for (uint32_t index = 0; index < 5; index += 1) {
        string_builder_append(&text, String{digits, sizeof(digits)});
        string_builder_append_byte(&text, ' ');
        string_builder_append(&text, string_from_c_string(names[index]));
        string_builder_append(&text, string_from_c_string(index == 4 ? "\n" : "\r\n"));
    }
    CHECK(test_file_write(test_git_path(&test_arena, path, ".git/packed-refs"), string_builder_string(&text)));
    arena_destroy(&text_arena);
    CHECK(git_refs_list(&repository, &test_arena, &refs, &ref_count, nullptr) == GitResult::Ok);
    CHECK(ref_count == 1 && string_equals(refs[0].name, string_literal("also-good")));

    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// A packed-refs file cut off at every size, as an interrupted copy leaves it: the reader refuses
// what the git program refuses, and never lists a ref whose name is the start of another's.
static void test_packed_refs_cut_off() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("packed-cut");
    test_git_run(&test_arena, path,
                 "git branch packed-1 && git branch packed-22 && git tag -a -m one tag-1 && git tag light && "
                 "git pack-refs --all");
    String file_path = test_git_path(&test_arena, path, ".git/packed-refs");
    String sound;
    test_file_read(file_path, &test_arena, &sound);
    CHECK(sound.data != nullptr && sound.size > 300);
    TestRef *oracle_refs = nullptr;
    uint32_t oracle_count = 0;
    test_refs_read_oracle(path, GIT_SHA1_SIZE, &oracle_refs, &oracle_count);
    CHECK(oracle_count == 5);
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    uint32_t accepted_count = 0;
    uint32_t asked_count = 0;
    uint32_t failure_count = 0;
    for (uint64_t cut_size = 0; sound.data != nullptr && cut_size <= sound.size && failure_count < 5; cut_size += 1) {
        uint64_t round_mark = test_arena.used_size;
        CHECK(test_file_write(file_path, string_slice(sound, 0, cut_size)));
        GitRef *refs = nullptr;
        uint32_t ref_count = 0;
        GitResult result = git_refs_list(&repository, &test_arena, &refs, &ref_count, nullptr);
        bool is_valid = result == GitResult::Ok || (result == GitResult::Corrupt && refs == nullptr && ref_count == 0);
        for (uint32_t ref_index = 0; ref_index < ref_count; ref_index += 1) {
            const TestRef *oracle_ref =
                test_refs_find(oracle_refs, oracle_count, refs[ref_index].kind, refs[ref_index].name);
            is_valid =
                is_valid && oracle_ref != nullptr && git_object_id_equals(oracle_ref->commit_id, refs[ref_index].commit_id);
        }
        GitObjectId commit_id;
        GitResult read_result = git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("packed-1"), &commit_id);
        is_valid = is_valid && (result == GitResult::Ok ? read_result == GitResult::Ok || read_result == GitResult::NotFound
                                                        : read_result == GitResult::Corrupt);
        // The git program is asked wherever the reader accepts the file, and at every fifth size.
        if (result == GitResult::Ok || cut_size % 5 == 0) {
            bool is_accepted_by_git = test_git_status(&test_arena, path, "git for-each-ref >/dev/null") == 0;
            is_valid = is_valid && is_accepted_by_git == (result == GitResult::Ok);
            if (is_valid && result == GitResult::Ok) is_valid = test_refs_match_git(&repository);
            accepted_count += is_accepted_by_git ? 1 : 0;
            asked_count += 1;
        }
        is_valid = is_valid && repository.scratch.used_size == 0;
        CHECK(is_valid);
        if (!is_valid) {
            failure_count += 1;
            printf(
                "  packed-refs cut off after %llu of %llu bytes: git_refs_list result %u with %u refs, git_ref_read result %u\n",
                (unsigned long long)cut_size, (unsigned long long)sound.size, (uint32_t)result, ref_count,
                (uint32_t)read_result);
        }
        arena_rewind(&test_arena, round_mark);
    }
    // The empty file, and the file up to the end of each of its lines but the one that tells what a tag leads to.
    CHECK(accepted_count >= 7 && asked_count > accepted_count + 50);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// More refs than the list may hold: the first GIT_REF_LIMIT of them and LimitExceeded.
static void test_ref_flood() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("ref-flood");
    GitObjectId commit_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD");
    test_git_run(&test_arena, path, "git checkout -q --detach && git branch -q -D main");
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitRef *refs = nullptr;
    uint32_t ref_count = 0;
    uint32_t packed_count = (uint32_t)test_git_scale(GIT_REF_LIMIT + 10, 2000);
    test_packed_refs_write(path, commit_id, packed_count, false);
    GitResult result = git_refs_list(&repository, &test_arena, &refs, &ref_count, nullptr);
    if (packed_count > GIT_REF_LIMIT) {
        CHECK(result == GitResult::LimitExceeded && ref_count == GIT_REF_LIMIT);
    } else {
        CHECK(result == GitResult::Ok && ref_count == packed_count);
    }
    CHECK(string_equals(refs[0].name, string_literal("b00000000")));
    CHECK(string_equals(refs[ref_count - 1].name,
                        packed_count > GIT_REF_LIMIT ? string_literal("b0001869F") : string_literal("b000007CF")));
    CHECK(git_object_id_equals(refs[ref_count - 1].commit_id, commit_id));
    Arena small_arena = arena_create(1 << 16);
    CHECK(git_refs_list(&repository, &small_arena, &refs, &ref_count, nullptr) == GitResult::ArenaFull);
    CHECK(small_arena.used_size == 0 && refs == nullptr && ref_count == 0 && repository.scratch.used_size == 0);
    arena_destroy(&small_arena);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// Scratch that cannot hold the names of all loose refs: the list is a part of the refs, and every
// ref in it leads to the commit its file names, not to the one that packed-refs still holds for it.
static void test_refs_with_little_scratch() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("refs-scratch");
    constexpr uint32_t BRANCH_COUNT = 1500;
    test_git_run(&test_arena, path, "git config core.logAllRefUpdates false && git checkout -q --detach");
    test_git_run(&test_arena, path,
                 "seq 1 %u | awk -v id=$(git rev-parse HEAD) '{ printf \"create refs/heads/p/r%%05d %%s\\n\", $1, id }' | "
                 "git update-ref --stdin && git pack-refs --all",
                 BRANCH_COUNT);
    test_git_run(&test_arena, path, "echo 2 > two.txt && git add . && git commit -q -m second");
    test_git_run(&test_arena, path,
                 "seq 1 %u | awk -v id=$(git rev-parse HEAD) '{ printf \"update refs/heads/p/r%%05d %%s\\n\", $1, id }' | "
                 "git update-ref --stdin",
                 BRANCH_COUNT);
    GitObjectId packed_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD~1");
    GitObjectId loose_id = test_git_rev_parse(&test_arena, path, GIT_SHA1_SIZE, "HEAD");
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitRef *refs = nullptr;
    uint32_t ref_count = 0;
    uint64_t list_mark = test_arena.used_size;
    CHECK(git_refs_list(&repository, &test_arena, &refs, &ref_count, nullptr) == GitResult::Ok &&
          ref_count == BRANCH_COUNT + 1);
    CHECK(git_object_id_equals(refs[0].commit_id, packed_id) && string_equals(refs[0].name, string_literal("main")));
    arena_rewind(&test_arena, list_mark);
    uint32_t partial_list_count = 0;
    uint64_t partial_ref_count = 0;
    uint64_t wrong_ref_count = 0;
    Arena *scratch = &repository.scratch;
    for (uint64_t free_size = 4096; free_size <= 512 * 1024; free_size += 12 * 1024) {
        // As if a caller's own tables filled scratch up to here.
        scratch->used_size = scratch->reserved_size - free_size;
        GitResult result = git_refs_list(&repository, &test_arena, &refs, &ref_count, nullptr);
        CHECK(scratch->used_size == scratch->reserved_size - free_size);
        arena_rewind(scratch, 0);
        CHECK(result == GitResult::Ok || result == GitResult::LimitExceeded);
        CHECK(result == GitResult::LimitExceeded || ref_count == BRANCH_COUNT + 1);
        for (uint32_t ref_index = 0; ref_index < ref_count; ref_index += 1) {
            bool is_main = string_equals(refs[ref_index].name, string_literal("main"));
            if (!git_object_id_equals(refs[ref_index].commit_id, is_main ? packed_id : loose_id)) wrong_ref_count += 1;
        }
        if (result == GitResult::LimitExceeded && ref_count > 0) {
            partial_list_count += 1;
            partial_ref_count += ref_count;
        }
        arena_rewind(&test_arena, list_mark);
    }
    CHECK(wrong_ref_count == 0);
    CHECK(partial_list_count >= 3 && partial_ref_count > BRANCH_COUNT);
    printf("  refs with little scratch: %u partial lists with %llu refs, %llu of them wrong\n", partial_list_count,
           (unsigned long long)partial_ref_count, (unsigned long long)wrong_ref_count);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

// Asks a job to stop once the functions of src/git have made `system_call_count` system calls.
struct TestCanceller {
    JobControl *control;
    uint64_t system_call_count;
    std::atomic<bool> is_running;
    std::atomic<bool> should_stop;
};

static void *test_canceller_run(void *argument) {
    TestCanceller *canceller = (TestCanceller *)argument;
    canceller->is_running.store(true);
    while (!canceller->should_stop.load()) {
        if (git_system_call_count.load() >= canceller->system_call_count) {
            canceller->control->is_cancel_requested.store(true);
            break;
        }
    }
    return nullptr;
}

// A list that is asked to stop stops between two refs: before it starts, and when another thread
// asks after a tenth of the system calls that the whole list makes.
static void test_refs_cancellation() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("refs-cancel");
    uint32_t branch_count = (uint32_t)test_git_scale(4000, 1000);
    test_git_run(&test_arena, path, "git config core.logAllRefUpdates false");
    test_git_run(
        &test_arena, path,
        "seq 1 %u | awk -v id=$(git rev-parse HEAD) '{ printf \"create refs/heads/many/r%%05d %%s\\n\", $1, id }' | "
        "git update-ref --stdin",
        branch_count);
    GitRepository repository;
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitRef *refs = nullptr;
    uint32_t ref_count = 0;
    uint64_t list_mark = test_arena.used_size;
    JobControl cancelled_control = {};
    cancelled_control.is_cancel_requested.store(true);
    CHECK(git_refs_list(&repository, &test_arena, &refs, &ref_count, &cancelled_control) == GitResult::Cancelled);
    CHECK(refs == nullptr && ref_count == 0 && test_arena.used_size == list_mark && repository.scratch.used_size == 0);

    // With loose refs, then with the same refs in packed-refs.
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        uint64_t system_calls_before = git_system_call_count.load();
        JobControl idle_control = {};
        CHECK(git_refs_list(&repository, &test_arena, &refs, &ref_count, &idle_control) == GitResult::Ok &&
              ref_count == branch_count + 1);
        uint64_t whole_system_call_count = git_system_call_count.load() - system_calls_before;
        arena_rewind(&test_arena, list_mark);
        CHECK(whole_system_call_count >= branch_count);
        bool has_stopped_early = false;
        for (uint32_t run = 0; run < 5 && !has_stopped_early; run += 1) {
            JobControl control = {};
            TestCanceller canceller = {};
            canceller.control = &control;
            system_calls_before = git_system_call_count.load();
            canceller.system_call_count = system_calls_before + whole_system_call_count / 10;
            pthread_t thread;
            int32_t thread_result = pthread_create(&thread, nullptr, test_canceller_run, &canceller);
            ASSERT(thread_result == 0);
            while (!canceller.is_running.load()) {}
            GitResult result = git_refs_list(&repository, &test_arena, &refs, &ref_count, &control);
            uint64_t system_call_count = git_system_call_count.load() - system_calls_before;
            canceller.should_stop.store(true);
            pthread_join(thread, nullptr);
            CHECK(result == GitResult::Cancelled && refs == nullptr && ref_count == 0);
            CHECK(test_arena.used_size == list_mark && repository.scratch.used_size == 0);
            has_stopped_early = result == GitResult::Cancelled && system_call_count < whole_system_call_count / 2;
        }
        CHECK(has_stopped_early);
        if (pass == 0) test_git_run(&test_arena, path, "git pack-refs --all && git repack -a -d -q");
    }
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

static void test_measurements() {
    uint64_t arena_mark = test_arena.used_size;
    String path = test_repository_create("measured");
    test_git_run(&test_arena, path,
                 "git branch packed-branch && git tag -a -m tag packed-tag && git pack-refs --all && "
                 "echo 2 > two.txt && git add . && git commit -q -m second && git gc -q");
    test_git_run(&test_arena, path, "echo 3 > three.txt && git add . && git commit -q -m third");
    GitRepository repository;
    printf("measurements%s:\n", memory_is_guarded() ? " (guarded)" : "");

    uint32_t open_count = (uint32_t)test_git_scale(500, 20);
    uint64_t system_calls_before = git_system_call_count.load();
    uint64_t start = time_now_nanoseconds();
    for (uint32_t open_index = 0; open_index < open_count; open_index += 1) {
        CHECK(git_repository_open(&repository, path) == GitResult::Ok);
        git_repository_close(&repository);
    }
    test_git_print_rate("git_repository_open and close", open_count, time_now_nanoseconds() - start);
    uint64_t open_system_calls = (git_system_call_count.load() - system_calls_before) / open_count;
    printf("  %-58s %10llu\n", "system calls per open and close", (unsigned long long)open_system_calls);
    CHECK(open_system_calls <= 60);

    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitHead head;
    GitObjectId commit_id;
    uint32_t read_count = (uint32_t)test_git_scale(20000, 200);
    // Read once before counting: the first read of a packed ref loads packed-refs and opens the pack.
    CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("packed-branch"), &commit_id) == GitResult::Ok);
    CHECK(git_ref_read(&repository, GitRefKind::Tag, string_literal("packed-tag"), &commit_id) == GitResult::Ok);

    system_calls_before = git_system_call_count.load();
    start = time_now_nanoseconds();
    for (uint32_t read_index = 0; read_index < read_count; read_index += 1) {
        uint64_t head_mark = test_arena.used_size;
        CHECK(git_head_read(&repository, &test_arena, &head) == GitResult::Ok);
        arena_rewind(&test_arena, head_mark);
    }
    test_git_print_rate("git_head_read (branch with a loose ref)", read_count, time_now_nanoseconds() - start);
    uint64_t head_system_calls = (git_system_call_count.load() - system_calls_before) / read_count;
    printf("  %-58s %10llu\n", "system calls per git_head_read", (unsigned long long)head_system_calls);
    CHECK(head_system_calls == 6);

    system_calls_before = git_system_call_count.load();
    start = time_now_nanoseconds();
    for (uint32_t read_index = 0; read_index < read_count; read_index += 1) {
        CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("main"), &commit_id) == GitResult::Ok);
    }
    test_git_print_rate("git_ref_read (loose ref, loose commit)", read_count, time_now_nanoseconds() - start);
    uint64_t loose_system_calls = (git_system_call_count.load() - system_calls_before) / read_count;
    printf("  %-58s %10llu\n", "system calls per git_ref_read, loose ref and commit",
           (unsigned long long)loose_system_calls);
    CHECK(loose_system_calls <= 10);

    system_calls_before = git_system_call_count.load();
    start = time_now_nanoseconds();
    for (uint32_t read_index = 0; read_index < read_count; read_index += 1) {
        CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("packed-branch"), &commit_id) ==
              GitResult::Ok);
    }
    test_git_print_rate("git_ref_read (packed ref, packed commit)", read_count, time_now_nanoseconds() - start);
    uint64_t packed_system_calls = (git_system_call_count.load() - system_calls_before) / read_count;
    printf("  %-58s %10llu\n", "system calls per git_ref_read, packed ref and commit",
           (unsigned long long)packed_system_calls);
    CHECK(packed_system_calls <= 8);

    system_calls_before = git_system_call_count.load();
    start = time_now_nanoseconds();
    uint64_t fingerprint = 0;
    for (uint32_t read_index = 0; read_index < read_count; read_index += 1)
        fingerprint ^= git_index_fingerprint(&repository);
    test_git_print_rate("git_index_fingerprint", read_count, time_now_nanoseconds() - start);
    CHECK(git_system_call_count.load() - system_calls_before == read_count);
    CHECK(fingerprint == 0);
    git_repository_close(&repository);

    uint32_t ref_count = (uint32_t)test_git_scale(10000, 500);
    test_git_run(&test_arena, path, "git config core.logAllRefUpdates false");
    test_git_run(
        &test_arena, path,
        "seq 1 %u | awk -v id=$(git rev-parse HEAD) '{ printf \"create refs/heads/many/r%%05d %%s\\n\", $1, id }' | "
        "git update-ref --stdin",
        ref_count);
    CHECK(git_repository_open(&repository, path) == GitResult::Ok);
    GitRef *refs = nullptr;
    uint32_t listed_count = 0;
    system_calls_before = git_system_call_count.load();
    start = time_now_nanoseconds();
    CHECK(git_refs_list(&repository, &test_arena, &refs, &listed_count, nullptr) == GitResult::Ok);
    uint64_t loose_elapsed = time_now_nanoseconds() - start;
    test_git_print_rate("git_refs_list, loose refs (refs per second)", listed_count, loose_elapsed);
    printf("  %-58s %10.1f\n", "system calls per loose ref",
           (double)(git_system_call_count.load() - system_calls_before) / (double)listed_count);
    CHECK(listed_count == ref_count + 3);
    test_git_run(&test_arena, path, "git pack-refs --all && git repack -a -d -q");
    system_calls_before = git_system_call_count.load();
    start = time_now_nanoseconds();
    CHECK(git_refs_list(&repository, &test_arena, &refs, &listed_count, nullptr) == GitResult::Ok);
    uint64_t packed_elapsed = time_now_nanoseconds() - start;
    test_git_print_rate("git_refs_list, packed refs (refs per second)", listed_count, packed_elapsed);
    printf("  %-58s %10.1f\n", "system calls per packed ref",
           (double)(git_system_call_count.load() - system_calls_before) / (double)listed_count);
    CHECK(listed_count == ref_count + 3);
    CHECK(string_equals(refs[1].name, string_literal("many/r00001")));
    start = time_now_nanoseconds();
    for (uint32_t read_index = 0; read_index < read_count; read_index += 1) {
        CHECK(git_ref_read(&repository, GitRefKind::LocalBranch, string_literal("many/r00400"), &commit_id) ==
              GitResult::Ok);
    }
    test_git_print_rate("git_ref_read among the packed refs", read_count, time_now_nanoseconds() - start);
    git_repository_close(&repository);
    arena_rewind(&test_arena, arena_mark);
}

int main() {
    test_arena = arena_create(1ull << 30);
    test_root = test_directory_create(&test_arena);
    test_git_environment_set(test_root);
    test_git_end_test("");

    test_object_id_functions();
    test_git_end_test("test_object_id_functions");
    test_open_and_head();
    test_git_end_test("test_open_and_head");
    test_not_a_repository();
    test_git_end_test("test_not_a_repository");
    test_linked_work_tree_and_submodule();
    test_git_end_test("test_linked_work_tree_and_submodule");
    test_configuration();
    test_git_end_test("test_configuration");
    test_configuration_include_loops();
    test_git_end_test("test_configuration_include_loops");
    test_unsupported_formats();
    test_git_end_test("test_unsupported_formats");
    test_refs();
    test_git_end_test("test_refs");
    test_path_precompose();
    test_git_end_test("test_path_precompose");
    test_clone_flags_and_sha256();
    test_git_end_test("test_clone_flags_and_sha256");
    test_damaged_ref_files();
    test_git_end_test("test_damaged_ref_files");
    test_packed_refs_shapes();
    test_git_end_test("test_packed_refs_shapes");
    test_packed_refs_cut_off();
    test_git_end_test("test_packed_refs_cut_off");
    test_ref_flood();
    test_git_end_test("test_ref_flood");
    test_refs_with_little_scratch();
    test_git_end_test("test_refs_with_little_scratch");
    test_refs_cancellation();
    test_git_end_test("test_refs_cancellation");
    test_measurements();
    test_git_end_test("test_measurements");

    test_directory_remove(test_root);
    arena_destroy(&test_arena);
    return test_finish("git_repository");
}
