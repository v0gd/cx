#include "test_app_git_oracle.h"

// Shapes of storage: however git keeps the objects and wherever the git directory lies, the
// application shows what the git program says; a format it does not read is named.

// Three commits on main and a branch at the first, with the changes of change_work_tree on top.
static String repository_with_history(const char *name, const char *init_options) {
    String directory = repository_create(name, init_options);
    commit_first(directory);
    git(directory, "git branch old");
    write_numbered_lines(directory, "changes.txt", 40, 11, " second");
    commit_all(directory, "second");
    write_file(directory, "kept.txt", "kept\nthird\n");
    commit_all(directory, "third");
    return directory;
}

static bool bases_are_expected(String directory) {
    bool is_equal = project_is_expected(directory, ORACLE_HEAD);
    is_equal = project_is_expected(directory, oracle_tip(GitRefKind::LocalBranch, "old")) && is_equal;
    return project_is_expected(directory, oracle_merge_base(GitRefKind::LocalBranch, "old")) && is_equal;
}

static void test_loose_and_packed() {
    String directory = repository_with_history("packs", "");
    change_work_tree(directory, " changed");
    CHECK(string_equals(git(directory, "ls .git/objects/pack | wc -l | tr -d ' '"), string_literal("0")));
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(bases_are_expected(directory));

    // One pack, while the editor holds what it read from the loose objects.
    git(directory, "git gc -q --prune=now && test -z \"$(find .git/objects -type f -path '*/[0-9a-f][0-9a-f]/*')\"");
    oracle_settle(project_index);
    CHECK(bases_are_expected(directory));

    // Many packs: every commit in a pack of its own, and a multi-pack index over them.
    for (uint32_t round = 0; round < 6; round += 1) {
        char text[64];
        snprintf(text, sizeof(text), "kept\nround %u\n", round);
        git(directory, "git stash -q -u");
        write_file(directory, "kept.txt", text);
        commit_all(directory, "round");
        git(directory, "git repack -q -d && git stash pop -q");
        oracle_settle(project_index);
        CHECK(project_is_expected(directory, ORACLE_HEAD));
    }
    CHECK(string_equals(git(directory, "ls .git/objects/pack/*.pack | wc -l | tr -d ' '"), string_literal("7")));
    git(directory, "git multi-pack-index write && test -f .git/objects/pack/multi-pack-index");
    oracle_settle(project_index);
    CHECK(bases_are_expected(directory));
    app_end();

    // Opened with the packs and the multi-pack index in place.
    app_begin(900, 500, 2.0f, &directory, 1);
    CHECK(bases_are_expected(directory));
    app_end();
}

// A file with a history of sixty versions, packed as a delta chain of depth 50, with offset deltas
// and with reference deltas. git itself keeps chains short, so the chain is made of thin packs, one
// per commit, each holding the new version as a delta of the one before; a repack then reuses the
// deltas of the packs it looks at first, which are the oldest here. The tree has one entry, so that
// no pack holds a tree as a delta and with it the full version of the blob before.
static void test_delta_chains() {
    String directory = repository_create("deltas", "");
    write_numbered_lines(directory, "changes.txt", 40, 0, "");
    commit_all(directory, "first");
    git(directory, "git branch old && git config gc.auto 0");
    git(directory, "for v in $(seq 1 60); do echo \"version $v adds this line, number $((v * 7919))\" >> changes.txt; "
                   "git commit -q -a -m v$v; "
                   "printf 'HEAD\\n^HEAD~1\\n' | git pack-objects -q --revs --thin --stdout | "
                   "git index-pack --stdin --fix-thin >/dev/null; "
                   "pack=$(ls -t .git/objects/pack/*.pack | head -1); "
                   "touch -t $(printf '2001010100%%02d' $((60 - v))) $pack ${pack%%.pack}.idx; "
                   "if [ $((v %% 20)) -eq 0 ]; then git tag v$v; fi; done; git prune-packed -q");
    write_file(directory, ".gitignore", "build/\n*.log\n");
    change_work_tree(directory, " changed");
    const char *const paths[] = {"changes.txt", "added.txt", "untracked.txt", "src/main.c"};
    for (uint32_t kind = 0; kind < 2; kind += 1) {
        git(directory, "git -c repack.useDeltaBaseOffset=%s repack -q -a -d --depth=50", kind == 0 ? "true" : "false");
        String depth = git(directory, "git verify-pack -v .git/objects/pack/*.idx | grep 'chain length' | tail -1");
        CHECK(string_starts_with(depth, string_literal("chain length = 50:")));
        app_begin(900, 500, 2.0f, &directory, 1);
        CHECK(oracle_project_is_expected(directory, ORACLE_HEAD, paths, 4));
        CHECK(oracle_project_is_expected(directory, oracle_tip(GitRefKind::LocalBranch, "old"), paths, 4));
        CHECK(oracle_project_is_expected(directory, oracle_tip(GitRefKind::Tag, "v20"), paths, 4));
        CHECK(oracle_project_is_expected(directory, oracle_tip(GitRefKind::Tag, "v40"), paths, 4));
        CHECK(oracle_project_is_expected(directory, oracle_merge_base(GitRefKind::Tag, "v60"), paths, 4));
        app_end();
    }
}

// Objects borrowed from another repository, a clone without the old history, and a clone that
// lacks the blobs of commits it never checked out.
static void test_alternates_shallow_and_partial() {
    String origin = repository_with_history("origin", "");
    git(origin, "git config uploadpack.allowFilter true && git config uploadpack.allowAnySHA1InWant true");
    git(files.directory, "git clone -q --shared origin borrowed && test -s borrowed/.git/objects/info/alternates");
    git(files.directory, "git -C borrowed branch old origin/old");
    String borrowed = {};
    CHECK(file_path_resolve(test_path(&files, "borrowed"), &git_arena, &borrowed) == FileResult::Ok);
    change_work_tree(borrowed, " changed");
    app_begin(900, 500, 2.0f, &borrowed, 1);
    CHECK(bases_are_expected(borrowed));
    CHECK(project_is_expected(borrowed, oracle_merge_base(GitRefKind::RemoteBranch, "origin/main")));
    app_end();

    git(files.directory, "git clone -q --depth 1 --no-single-branch 'file://%s' shallow && test -f shallow/.git/shallow",
        test_c_string(origin));
    String shallow = {};
    CHECK(file_path_resolve(test_path(&files, "shallow"), &git_arena, &shallow) == FileResult::Ok);
    change_work_tree(shallow, " changed");
    app_begin(900, 500, 2.0f, &shallow, 1);
    uint32_t project_index = project_of(shallow);
    CHECK(project_is_expected(shallow, ORACLE_HEAD));
    CHECK(project_is_expected(shallow, oracle_tip(GitRefKind::RemoteBranch, "origin/old")));
    // The commit where origin/old and HEAD parted lies behind the boundary: git finds none either.
    CHECK(test_git_status(&git_arena, shallow, "git merge-base HEAD origin/old") != 0);
    CHECK(choose_base(project_index, ProjectGitBaseKind::MergeBase, GitRefKind::RemoteBranch, "origin/old"));
    CHECK(app.projects[project_index].git.base_state == ProjectGitBaseState::Failed);
    CHECK(message_is("shallow: no diff, an object of the base is missing because the clone is shallow"));
    app_end();

    git(files.directory, "git clone -q --filter=blob:none 'file://%s' partial", test_c_string(origin));
    String partial = {};
    CHECK(file_path_resolve(test_path(&files, "partial"), &git_arena, &partial) == FileResult::Ok);
    // The blobs of the first commit were never fetched; nothing here asks git for them.
    String missing = git(partial, "git rev-list --objects --missing=print origin/old | grep -c '^?'");
    CHECK(!string_equals(missing, string_literal("0")));
    app_begin(900, 500, 2.0f, &partial, 1);
    project_index = project_of(partial);
    CHECK(oracle_project_is_expected(partial, ORACLE_HEAD, TEXT_PATHS, 3));
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::RemoteBranch, "origin/old"));
    CHECK(app.projects[project_index].git.base_state == ProjectGitBaseState::Resolved);
    // kept.txt differs from the first commit, whose blob is absent; src/main.c is the same blob.
    uint32_t tab_index = open_file(partial, "kept.txt");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None &&
          app.tabs[tab_index].git.problem == ProjectGitProblem::ObjectMissing);
    CHECK(string_ends_with(status_line_message(&app),
                           string_literal(": no diff, an object of the base is missing because the clone is partial")));
    app.is_draw_needed = true;
    app_run_until_idle(&app);
    CHECK(status_has_item("no diff: an object is missing"));
    save_frame("partial-clone-no-base");
    tab_index = open_file(partial, "src/main.c");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Present && app.tabs[tab_index].diff.hunks.count == 0);
    // The file is still an editor's file: typing and saving work.
    CHECK(run("text typed\nkey Command+S\nwait"));
    CHECK(app.tabs[tab_index].diff.hunks.count == 1);
    CHECK(string_equals(git(partial, "git rev-list --objects --missing=print origin/old | grep -c '^?'"), missing));
    app_end();
}

// The git directory lies elsewhere: a linked work tree, a ".git" file, a submodule.
static void test_git_directory_elsewhere() {
    String directory = repository_with_history("main-tree", "");
    git(directory, "git worktree add -q ../linked old && git -C ../linked checkout -q -b linked-branch");
    String linked = {};
    CHECK(file_path_resolve(test_path(&files, "linked"), &git_arena, &linked) == FileResult::Ok);
    write_file(linked, "kept.txt", "kept\nin the linked work tree\n");
    commit_all(linked, "linked");
    change_work_tree(linked, " linked");
    change_work_tree(directory, " changed");
    String both[2] = {directory, linked};
    app_begin(900, 500, 2.0f, both, 2);
    CHECK(bases_are_expected(directory));
    CHECK(bases_are_expected(linked));
    CHECK(project_is_expected(linked, oracle_merge_base(GitRefKind::LocalBranch, "main")));
    // A commit in the main work tree moves main, which the linked one compares with.
    uint32_t linked_index = project_of(linked);
    CHECK(project_is_expected(linked, oracle_tip(GitRefKind::LocalBranch, "main")));
    git(directory, "git commit -q -m fourth -- src/main.c");
    oracle_settle(linked_index);
    oracle_settle(project_of(directory));
    CHECK(base_commit_is(linked_index, linked, "main") &&
          project_is_expected(linked, oracle_tip(GitRefKind::LocalBranch, "main")));
    CHECK(project_is_expected(directory, ORACLE_HEAD));
    app_end();

    // A work tree linked to a bare repository, which has none of its own.
    git(files.directory, "git clone -q --bare main-tree bare-common.git && "
                         "git -C bare-common.git worktree add -q -b of-bare ../tree-of-bare main");
    String of_bare = {};
    CHECK(file_path_resolve(test_path(&files, "tree-of-bare"), &git_arena, &of_bare) == FileResult::Ok);
    CHECK(string_equals(git(of_bare, "git rev-parse --is-bare-repository"), string_literal("false")));
    change_work_tree(of_bare, " of bare");
    app_begin(900, 500, 2.0f, &of_bare, 1);
    CHECK(bases_are_expected(of_bare));
    CHECK(project_is_expected(of_bare, oracle_merge_base(GitRefKind::LocalBranch, "linked-branch")));
    app_end();

    git(files.directory, "git init -q -b main --separate-git-dir elsewhere.git separate && test -f separate/.git");
    String separate = {};
    CHECK(file_path_resolve(test_path(&files, "separate"), &git_arena, &separate) == FileResult::Ok);
    commit_first(separate);
    git(separate, "git branch old");
    change_work_tree(separate, " changed");
    app_begin(900, 500, 2.0f, &separate, 1);
    CHECK(bases_are_expected(separate));
    app_end();
}

// Takes `path` out of the expected changes. False when git did not report it.
static bool expected_change_remove(const char *path) {
    for (uint32_t index = 0; index < expected_change_count; index += 1) {
        if (!string_equals(expected_changes[index].path, string_from_c_string(path))) continue;
        expected_changes[index] = expected_changes[expected_change_count - 1];
        expected_change_count -= 1;
        return true;
    }
    return false;
}

static void test_submodule() {
    String inner_origin = repository_with_history("inner-origin", "");
    String outer = repository_with_history("outer", "");
    git(outer, "git -c protocol.file.allow=always submodule --quiet add '%s' inner && git commit -q -m submodule",
        test_c_string(inner_origin));
    String inner = path_in(outer, "inner");
    git(inner, "git branch old origin/old");
    change_work_tree(inner, " inner");
    change_work_tree(outer, " changed");
    String both[2] = {outer, inner};
    app_begin(900, 500, 2.0f, both, 2);
    // The submodule as a project of its own.
    CHECK(bases_are_expected(inner));
    // From the outer project it is one entry, which is never entered: where git calls the entry
    // modified because the submodule holds changes or has another commit checked out, the list
    // does not; it compares the commit the git index of the outer repository records.
    uint32_t outer_index = project_of(outer);
    CHECK(choose_base(outer_index, ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""));
    oracle_settle(outer_index);
    String revision = oracle_revision(outer, ORACLE_HEAD);
    oracle_expect_changes(outer, revision, ".");
    CHECK(expected_change_remove("inner") && changed_files_are_expected(outer_index));
    // A file of the submodule opened in a tab of the outer project belongs to the other repository.
    uint32_t tab_index = tab_open(&app, outer_index, path_in(outer, "inner/kept.txt"));
    app_run_until_idle(&app);
    CHECK(tab_index != INVALID_INDEX && app.tabs[tab_index].diff.base_kind == DiffBaseKind::None &&
          app.tabs[tab_index].git.problem == ProjectGitProblem::OtherRepository);
    git(inner, "git stash -q -u && git checkout -q old");
    oracle_settle(outer_index);
    oracle_expect_changes(outer, revision, ".");
    CHECK(expected_change_remove("inner") && changed_files_are_expected(outer_index));
    // Once the outer git index records the other commit, both call it modified.
    git(outer, "git add inner");
    oracle_settle(outer_index);
    CHECK(oracle_changed_files_are_expected(outer_index, outer, revision, "."));
    app_end();
}

// A bare repository has no work tree: its directory is a project without a diff.
static void test_bare_repository() {
    repository_with_history("bare-origin", "");
    git(files.directory, "git clone -q --bare bare-origin bare.git");
    String bare = {};
    CHECK(file_path_resolve(test_path(&files, "bare.git"), &git_arena, &bare) == FileResult::Ok);
    app_begin(900, 500, 2.0f, &bare, 1);
    uint32_t project_index = project_of(bare);
    CHECK(app.projects[project_index].git.repository_state == ProjectGitRepositoryState::Absent);
    uint32_t tab_index = open_file(bare, "HEAD");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None);
    CHECK(!project_git_open_base_picker(&app, project_index));
    CHECK(message_is("bare.git: no base to choose: the project is in no git repository"));
    save_frame("bare-repository");
    app_end();
}

// Formats: SHA-256 object ids are read like SHA-1; reftable refs are not read, which is said.
static void test_formats() {
    String directory = repository_with_history("sha256", "--object-format=sha256");
    CHECK(git(directory, "git rev-parse HEAD").size == 64);
    change_work_tree(directory, " changed");
    git(directory, "git tag -a -m annotated annotated HEAD~1");
    app_begin(900, 500, 2.0f, &directory, 1);
    CHECK(bases_are_expected(directory));
    CHECK(project_is_expected(directory, oracle_merge_base(GitRefKind::Tag, "annotated")));
    git(directory, "git gc -q --prune=now");
    oracle_settle(project_of(directory));
    CHECK(bases_are_expected(directory));
    app_end();

    // What git writes for a repository with reftable refs, which the git program here is too old to make.
    String reftable = repository_with_history("reftable", "");
    change_work_tree(reftable, " changed");
    git(reftable, "git config core.repositoryformatversion 1 && git config extensions.refStorage reftable");
    git(reftable,
        "rm -rf .git/refs .git/packed-refs && mkdir -p .git/refs .git/reftable && touch .git/reftable/tables.list");
    git(reftable,
        "echo 'this repository uses the reftable format' > .git/refs/heads && echo 'ref: refs/heads/.invalid' > .git/HEAD");
    app_begin(900, 500, 2.0f, &reftable, 1);
    uint32_t project_index = project_of(reftable);
    CHECK(app.projects[project_index].git.repository_state == ProjectGitRepositoryState::Unreadable);
    uint32_t tab_index = open_file(reftable, "changes.txt");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None);
    app.is_draw_needed = true;
    app_run_until_idle(&app);
    CHECK(status_has_item("no diff: the repository is unreadable"));
    CHECK(!project_git_open_base_picker(&app, project_index));
    CHECK(message_is(
        "reftable: no base to choose, the repository could not be read: it uses a format this editor does not read "
        "(reftable refs)"));
    save_frame("reftable");
    // Everything else works: the file is edited and saved.
    CHECK(run("text typed\nkey Command+S\nwait"));
    CHECK(string_starts_with(git_bytes(reftable, "cat changes.txt", 1 << 16), string_literal("typedline 0 changed")));
    app_end();
}

int main() {
    project_git_tests_begin();
    test_loose_and_packed();
    end_test("loose and packed");
    test_delta_chains();
    end_test("delta chains");
    test_alternates_shallow_and_partial();
    end_test("alternates, shallow, partial");
    test_git_directory_elsewhere();
    end_test("git directory elsewhere");
    test_submodule();
    end_test("submodule");
    test_bare_repository();
    end_test("bare repository");
    test_formats();
    end_test("formats");
    project_git_tests_end();
    return test_finish("app_git_oracle_storage");
}
