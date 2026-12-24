#include "test_app_git_oracle.h"

// Shapes of history and of refs: what the application shows for each is what the git program says.

static void test_no_commit_yet() {
    String directory = repository_create("unborn", "");
    git(directory, "mkdir -p src build");
    write_file(directory, ".gitignore", "build/\n");
    write_file(directory, "kept.txt", "kept\n");
    write_file(directory, "changes.txt", "one\ntwo\n");
    write_file(directory, "src/main.c", "int main() {}\n");
    change_work_tree(directory, " changed");
    git(directory, "git add kept.txt");
    app_begin(900, 500, 2.0f, &directory, 1);
    CHECK(project_is_expected(directory, ORACLE_HEAD));
    CHECK(status_has_item("main") && status_has_item("base: HEAD (no commit yet)"));
    // A merge base with a ref needs a commit on both sides; there is no ref to choose either.
    uint32_t project_index = project_of(directory);
    CHECK(app.git_tables.base_picker.ref_count == 0);
    // The first commit: the base becomes that commit.
    commit_all(directory, "first");
    oracle_settle(project_index);
    CHECK(project_is_expected(directory, ORACLE_HEAD));
    CHECK(status_has_item("base: HEAD"));
    app_end();
}

static void test_one_commit_and_detached_head() {
    String directory = repository_create("one", "");
    commit_first(directory);
    change_work_tree(directory, " changed");
    app_begin(900, 500, 2.0f, &directory, 1);
    CHECK(project_is_expected(directory, ORACLE_HEAD));
    CHECK(project_is_expected(directory, oracle_tip(GitRefKind::LocalBranch, "main")));
    CHECK(project_is_expected(directory, oracle_merge_base(GitRefKind::LocalBranch, "main")));
    uint32_t project_index = project_of(directory);
    git(directory, "git checkout -q --detach");
    oracle_settle(project_index);
    CHECK(project_is_expected(directory, ORACLE_HEAD));
    CHECK(app.projects[project_index].git.head.is_detached && status_item_starting_with("detached ") != nullptr);
    CHECK(project_is_expected(directory, oracle_merge_base(GitRefKind::LocalBranch, "main")));
    app_end();
}

// main and the branches around it: one ahead, one behind, one that diverged, one without a common
// commit, and two that merged each other crosswise, which have two merge bases.
static void test_branches() {
    String directory = repository_create("branches", "");
    commit_first(directory);
    git(directory, "git branch behind");
    write_numbered_lines(directory, "changes.txt", 40, 11, " second");
    commit_all(directory, "second");
    git(directory, "git branch diverged && git branch left && git branch right");
    write_file(directory, "kept.txt", "kept\nand more on main\n");
    commit_all(directory, "third");
    git(directory, "git checkout -q -b ahead");
    write_file(directory, "ahead.txt", "ahead\n");
    commit_all(directory, "ahead");
    git(directory, "git checkout -q diverged");
    write_file(directory, "src/main.c", "int main() {\n    return 2;\n}\n");
    write_file(directory, "diverged.txt", "diverged\n");
    commit_all(directory, "diverged");
    git(directory, "git checkout -q --orphan unrelated && git rm -q -rf . && rm -rf src");
    write_file(directory, "changes.txt", "nothing in common\n");
    commit_all(directory, "unrelated");
    // left and right each get a commit and then merge the other's first commit.
    git(directory, "git checkout -q left");
    write_file(directory, "left.txt", "left\n");
    git(directory, "git add -A && GIT_COMMITTER_DATE='1700000100 +0000' git commit -q -m left");
    git(directory, "git checkout -q right");
    write_file(directory, "right.txt", "right\n");
    git(directory, "git add -A && GIT_COMMITTER_DATE='1700000200 +0000' git commit -q -m right");
    git(directory, "git tag right-first && GIT_COMMITTER_DATE='1700000300 +0000' git merge -q --no-ff -m cross left");
    git(directory,
        "git checkout -q left && GIT_COMMITTER_DATE='1700000400 +0000' git merge -q --no-ff -m cross right-first");
    CHECK(string_find_byte(git(directory, "git merge-base --all left right"), '\n', 0) != INVALID_OFFSET);
    git(directory, "git checkout -q main");
    change_work_tree(directory, " changed");

    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const char *const names[] = {"behind", "ahead", "diverged", "left", "right"};
    for (uint32_t index = 0; index < 5; index += 1) {
        CHECK(project_is_expected(directory, oracle_tip(GitRefKind::LocalBranch, names[index])));
        CHECK(project_is_expected(directory, oracle_merge_base(GitRefKind::LocalBranch, names[index])));
    }
    // The two merge bases of left and right: git prints one, and that is the one in use.
    git(directory, "git stash -q -u && git checkout -q left");
    oracle_settle(project_index);
    CHECK(oracle_project_is_expected(directory, oracle_merge_base(GitRefKind::LocalBranch, "right"), TEXT_PATHS, 3));
    git(directory, "git checkout -q right");
    oracle_settle(project_index);
    CHECK(oracle_project_is_expected(directory, oracle_merge_base(GitRefKind::LocalBranch, "left"), TEXT_PATHS, 3));
    git(directory, "git checkout -q main && git stash pop -q");
    oracle_settle(project_index);

    // No common commit: the tip is compared like any other; a merge base does not exist, which
    // the base item says, and the base in use stays.
    CHECK(project_is_expected(directory, oracle_tip(GitRefKind::LocalBranch, "unrelated")));
    CHECK(test_git_status(&git_arena, directory, "git merge-base HEAD unrelated") != 0);
    CHECK(choose_base(project_index, ProjectGitBaseKind::MergeBase, GitRefKind::LocalBranch, "unrelated"));
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(project_git->base_state == ProjectGitBaseState::Failed &&
          project_git->problem == ProjectGitProblem::NoCommonCommit);
    CHECK(message_is("branches: no diff, the base ref and HEAD share no commit"));
    CHECK(status_item_starting_with("base: unrelated (merge base)") != nullptr);
    app_end();
}

// Opens the base picker and saves a frame of it, with `text` in its field.
static void save_picker_frame(uint32_t project_index, const char *text, const char *name) {
    CHECK(project_git_open_base_picker(&app, project_index));
    app_run_until_idle(&app);
    if (text[0] != 0) {
        char step[256];
        snprintf(step, sizeof(step), "text %s\nwait", text);
        CHECK(run(step));
    }
    save_frame(name);
    project_git_close_base_picker(&app);
    app_run_until_idle(&app);
}

// Names git allows and kinds of refs: every one the base picker lists can be chosen, as tip and as
// merge base, and gives the base git gives.
static void test_ref_names_and_kinds() {
    String directory = repository_create("names", "");
    commit_first(directory);
    git(directory, "git branch feature/deep/name && git branch v1.2.x && git branch 'ünïcödé-分支' && git branch same");
    git(directory, "git update-ref refs/heads/HEAD HEAD && git update-ref refs/remotes/origin/main HEAD");
    git(directory, "git symbolic-ref refs/remotes/origin/HEAD refs/remotes/origin/main");
    write_file(directory, "kept.txt", "kept\nsecond\n");
    commit_all(directory, "second");
    git(directory, "git tag same && git tag light && git tag -a -m annotated annotated HEAD~1");
    git(directory, "git tag -a -m 'tag of a tag' nested annotated && git tag -a -m 'and one more' twice-nested nested");
    git(directory, "git tag tree-tag HEAD^{tree} && git tag -a -m blob blob-tag HEAD:kept.txt");
    git(directory,
        "git symbolic-ref refs/heads/alias refs/heads/same && git symbolic-ref refs/heads/alias-of-alias refs/heads/alias");
    git(directory, "git update-ref refs/remotes/origin/topic/one HEAD~1 && git update-ref refs/remotes/fork/main HEAD");
    change_work_tree(directory, " changed");

    struct Choice {
        GitRefKind kind;
        const char *name;
    };
    const Choice choices[] = {
        {GitRefKind::LocalBranch, "feature/deep/name"},
        {GitRefKind::LocalBranch, "v1.2.x"},
        {GitRefKind::LocalBranch, "ünïcödé-分支"},
        {GitRefKind::LocalBranch, "same"},
        {GitRefKind::Tag, "same"},
        {GitRefKind::LocalBranch, "HEAD"},
        {GitRefKind::Tag, "annotated"},
        {GitRefKind::Tag, "nested"},
        {GitRefKind::Tag, "twice-nested"},
        {GitRefKind::LocalBranch, "alias-of-alias"},
        {GitRefKind::RemoteBranch, "origin/topic/one"},
        {GitRefKind::RemoteBranch, "fork/main"},
    };
    // Loose refs, then all of them packed with peeled lines, then packed without peeled lines,
    // as an old git or another implementation writes them.
    for (uint32_t storage = 0; storage < 3; storage += 1) {
        if (storage == 1)
            git(directory, "git pack-refs --all && test -z \"$(find .git/refs -type f | grep -v 'alias\\|HEAD')\"");
        if (storage == 2) {
            git(directory, "grep -v '^[#^]' .git/packed-refs > packed && mv packed .git/packed-refs");
        }
        app_begin(900, 500, 2.0f, &directory, 1);
        uint32_t project_index = project_of(directory);
        for (uint32_t index = 0; index < sizeof(choices) / sizeof(choices[0]); index += 1) {
            CHECK(
                oracle_project_is_expected(directory, oracle_tip(choices[index].kind, choices[index].name), TEXT_PATHS, 2));
            if (storage != 0) continue;
            CHECK(oracle_project_is_expected(directory, oracle_merge_base(choices[index].kind, choices[index].name),
                                             TEXT_PATHS, 2));
        }
        // A tag of a tree or of a blob names no commit: it is not listed and cannot be the base.
        CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "tree-tag"));
        CHECK(app.projects[project_index].git.problem == ProjectGitProblem::RefGone);
        CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "blob-tag"));
        CHECK(app.projects[project_index].git.problem == ProjectGitProblem::RefGone);
        CHECK(choose_base(project_index, ProjectGitBaseKind::MergeBase, GitRefKind::LocalBranch, "ünïcödé-分支"));
        if (storage == 0) {
            save_picker_frame(project_index, "", "picker-names");
            save_picker_frame(project_index, "same", "picker-names-filtered");
        }
        app_end();
    }
}

// Refs come and go while the editor runs: the base follows its ref, says when it is gone, and
// takes it up again when it is back.
static void test_refs_removed_and_created() {
    String directory = repository_create("coming", "");
    commit_first(directory);
    git(directory, "git branch other");
    write_file(directory, "kept.txt", "kept\nsecond\n");
    commit_all(directory, "second");
    change_work_tree(directory, " changed");
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    OracleBase other = oracle_tip(GitRefKind::LocalBranch, "other");
    CHECK(project_is_expected(directory, other));

    git(directory, "git branch -q -D other");
    oracle_settle(project_index);
    CHECK(project_git->base_state == ProjectGitBaseState::Failed && project_git->problem == ProjectGitProblem::RefGone);
    CHECK(message_is("coming: no diff, the base ref no longer exists; choose another base"));
    // Created again at another commit, then moved, packed, and removed while packed.
    git(directory, "git branch other HEAD");
    oracle_settle(project_index);
    CHECK(project_git->base_state == ProjectGitBaseState::Resolved && project_is_expected(directory, other));
    git(directory, "git branch -q -f other HEAD~1 && git pack-refs --all");
    oracle_settle(project_index);
    CHECK(base_commit_is(project_index, directory, "HEAD~1") && project_is_expected(directory, other));
    git(directory, "git branch -q -D other");
    oracle_settle(project_index);
    CHECK(project_git->base_state == ProjectGitBaseState::Failed && project_git->problem == ProjectGitProblem::RefGone);
    git(directory, "git tag other HEAD && git branch other/deeper HEAD~1 2>/dev/null || git branch other-2 HEAD~1");
    oracle_settle(project_index);
    CHECK(project_git->base_state == ProjectGitBaseState::Failed);
    CHECK(project_is_expected(directory, oracle_tip(GitRefKind::Tag, "other")));
    app_end();
}

// Many refs: the base picker lists what git lists, loose and packed.
static void test_many_refs() {
    String directory = repository_create("many", "");
    commit_first(directory);
    write_file(directory, "kept.txt", "kept\nsecond\n");
    commit_all(directory, "second");
    // Ten thousand of each kind with CX_SOAK=1.
    uint32_t count = getenv("CX_SOAK") != nullptr ? 10000 : (uint32_t)test_git_scale(2000, 300);
    git(directory,
        "first=$(git rev-parse HEAD~1); second=$(git rev-parse HEAD); "
        "for i in $(seq 1 %u); do echo \"create refs/heads/topic/$((i %% 97))/b$i $first\"; "
        "echo \"create refs/tags/v$i $second\"; done | git update-ref --stdin",
        count / 2);
    git(directory, "git pack-refs --all");
    git(directory,
        "first=$(git rev-parse HEAD~1); for i in $(seq 1 %u); do echo \"create refs/heads/loose/b$i $first\"; "
        "echo \"create refs/remotes/origin/r$i $first\"; done | git update-ref --stdin",
        count / 2);
    // Twenty remotes with the two branches that stand in front of HEAD: more than may stand there.
    git(directory, "first=$(git rev-parse HEAD~1); for i in $(seq 10 29); do echo \"create refs/remotes/r$i/main $first\"; "
                   "echo \"create refs/remotes/r$i/master $first\"; done | git update-ref --stdin");
    change_work_tree(directory, " changed");
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    CHECK(oracle_refs_are_expected(project_index, directory));
    printf("  %u refs listed and compared with git for-each-ref in %.0f ms\n", oracle_listed_ref_count,
           (double)(time_now_nanoseconds() - start_nanoseconds) / 1e6);
    CHECK(oracle_listed_ref_count == 2 * count + 1 + 40);
    CHECK(project_is_expected(directory, oracle_merge_base(GitRefKind::LocalBranch, "topic/5/b5")));
    CHECK(project_is_expected(directory, oracle_tip(GitRefKind::RemoteBranch, "origin/r7")));
    save_picker_frame(project_index, "b12", "picker-many");
    app_end();
}

int main() {
    project_git_tests_begin();
    test_no_commit_yet();
    end_test("no commit yet");
    test_one_commit_and_detached_head();
    end_test("one commit, detached HEAD");
    test_branches();
    end_test("branches");
    test_ref_names_and_kinds();
    end_test("ref names and kinds");
    test_refs_removed_and_created();
    end_test("refs removed and created");
    test_many_refs();
    end_test("many refs");
    project_git_tests_end();
    return test_finish("app_git_oracle_history");
}
