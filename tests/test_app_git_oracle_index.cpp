#include "test_app_git_oracle.h"

// Shapes of the git index: the changed files are what the git program reports whatever version
// and extensions the index has, and whatever its entries are marked with.

static String repository_with_branch(const char *name) {
    String directory = repository_create(name, "");
    commit_first(directory);
    git(directory, "mkdir -p docs/deep && echo notes > docs/deep/notes.md && echo read > docs/read.md");
    commit_all(directory, "docs");
    git(directory, "git branch old HEAD~1");
    return directory;
}

static uint32_t index_version(String directory) {
    String version = git(directory, "od -An -j4 -N4 -tu1 .git/index | awk '{ print $4 }'");
    uint64_t value = 0;
    CHECK(string_parse_uint64(version, &value));
    return (uint32_t)value;
}

static bool both_bases_are_expected(String directory) {
    bool is_equal = project_is_expected(directory, ORACLE_HEAD);
    return project_is_expected(directory, oracle_tip(GitRefKind::LocalBranch, "old")) && is_equal;
}

static void test_versions_and_extensions() {
    String directory = repository_with_branch("versions");
    change_work_tree(directory, " changed");
    CHECK(index_version(directory) == 2);
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(both_bases_are_expected(directory));

    // Version 3: an entry with an extended flag.
    write_file(directory, "intended.txt", "intended\n");
    git(directory, "git add -N intended.txt");
    CHECK(index_version(directory) == 3);
    oracle_settle(project_index);
    CHECK(both_bases_are_expected(directory));

    git(directory, "git update-index --index-version 4");
    CHECK(index_version(directory) == 4);
    oracle_settle(project_index);
    CHECK(both_bases_are_expected(directory));

    // The untracked cache and the extension of a file system monitor, whose hook says that
    // everything may have changed.
    write_file(directory, "monitor.sh", "#!/bin/sh\nprintf 'token\\0/\\0'\n");
    git(directory, "chmod +x monitor.sh && echo monitor.sh >> .git/info/exclude");
    git(directory, "git config core.fsmonitor \"$PWD/monitor.sh\" && git config core.untrackedCache true");
    git(directory, "git update-index --untracked-cache --fsmonitor && git status >/dev/null");
    CHECK(!string_equals(git(directory, "grep -c UNTR .git/index || true"), string_literal("0")));
    CHECK(!string_equals(git(directory, "grep -c FSMN .git/index || true"), string_literal("0")));
    oracle_settle(project_index);
    CHECK(both_bases_are_expected(directory));
    app_end();
}

// A split index keeps most entries in a shared file, which is not read: the changed files are not
// listed, which is said, and the diff of a file, which needs no index, is there all the same.
static void test_split_index() {
    String directory = repository_with_branch("split");
    change_work_tree(directory, " changed");
    git(directory, "git update-index --split-index && ls .git/sharedindex.* >/dev/null");
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_git_changed_files(&app, project_index).generation == 0);
    CHECK(message_is("split: the changed files could not be listed: it uses a format this editor does not read"));
    String revision = oracle_revision(directory, ORACLE_HEAD);
    OracleHunks hunks_result = OracleHunks::Different;
    CHECK(oracle_check_file(directory, revision, "changes.txt", &hunks_result) != INVALID_INDEX);
    CHECK(oracle_base_is_expected(project_index, directory, revision) && oracle_refs_are_expected(project_index, directory));
    save_frame("split-index");
    // Back to one file: the list appears by itself.
    git(directory, "git update-index --no-split-index");
    oracle_settle(project_index);
    CHECK(project_is_expected(directory, ORACLE_HEAD));
    app_end();
}

// Entries the user marked: git does not look at them, and neither does the list.
static void test_marked_entries() {
    String directory = repository_with_branch("marked");
    change_work_tree(directory, " changed");
    write_file(directory, "kept.txt", "kept\nchanged but assumed unchanged\n");
    write_file(directory, "docs/read.md", "changed but skipped\n");
    git(directory, "git update-index --assume-unchanged kept.txt && git update-index --skip-worktree docs/read.md");
    write_file(directory, "intended.txt", "intended\n");
    git(directory, "git add -N intended.txt");
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const char *const paths[] = {"changes.txt", "src/main.c", "intended.txt"};
    CHECK(oracle_project_is_expected(directory, ORACLE_HEAD, paths, 3));
    CHECK(oracle_project_is_expected(directory, oracle_tip(GitRefKind::LocalBranch, "old"), paths, 3));
    // The tab of a marked file shows what the file is against the base, whatever the mark says:
    // git diff prints nothing for it.
    CHECK(choose_base(project_index, ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""));
    uint32_t tab_index = open_file(directory, "kept.txt");
    CHECK(tab_matches_base(tab_index, directory, "HEAD", "kept.txt") && app.tabs[tab_index].diff.hunks.count == 1);
    CHECK(git(directory, "git diff HEAD -- kept.txt").size == 0);
    app_end();
}

// The changed files of a project with a sparse index: what git reports without the paths below
// `sparse_directory`, which the index holds as one entry that the list does not look into.
static bool sparse_index_changes_are_expected(String directory, OracleBase base, const char *sparse_directory) {
    uint32_t project_index = project_of(directory);
    uint64_t used_size = git_arena.used_size;
    CHECK(choose_base(project_index, base.kind, base.ref_kind, base.ref_name));
    oracle_settle(project_index);
    String revision = oracle_revision(directory, base);
    oracle_expect_changes(directory, revision, ".");
    uint32_t kept_count = 0;
    uint32_t dropped_count = 0;
    for (uint32_t index = 0; index < expected_change_count; index += 1) {
        if (string_starts_with(expected_changes[index].path, string_from_c_string(sparse_directory))) {
            dropped_count += 1;
            continue;
        }
        expected_changes[kept_count] = expected_changes[index];
        kept_count += 1;
    }
    expected_change_count = kept_count;
    bool is_equal = dropped_count > 0 && changed_files_are_expected(project_index) &&
                    oracle_base_is_expected(project_index, directory, revision) &&
                    oracle_head_is_expected(project_index, directory);
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

// A sparse checkout in cone mode: the files outside the cone are absent on purpose, and git takes
// them as their index entries. With a sparse index the directories outside the cone are one entry
// each: what differs from the base below them, and what the user makes there, git reports and the
// list does not.
static void test_sparse_checkout() {
    for (uint32_t kind = 0; kind < 2; kind += 1) {
        String directory = repository_with_branch(kind == 0 ? "sparse" : "sparse-index");
        git(directory, "git sparse-checkout init --cone %s && git sparse-checkout set src",
            kind == 0 ? "--no-sparse-index" : "--sparse-index");
        CHECK(!test_path_exists(path_in(directory, "docs/read.md")));
        bool has_directory_entries =
            !string_equals(git(directory, "git ls-files --sparse | grep -c '/$' || true"), string_literal("0"));
        CHECK(has_directory_entries == (kind == 1));
        write_file(directory, "src/main.c", "int main() {\n    return 3;\n}\n");
        write_file(directory, "src/new.c", "new\n");
        write_file(directory, "kept.txt", "kept\nand changed\n");
        app_begin(900, 500, 2.0f, &directory, 1);
        uint32_t project_index = project_of(directory);
        const char *const paths[] = {"src/main.c", "src/new.c", "kept.txt"};
        OracleBase old = oracle_tip(GitRefKind::LocalBranch, "old");
        CHECK(oracle_project_is_expected(directory, ORACLE_HEAD, paths, 3));
        if (kind == 0) {
            CHECK(oracle_project_is_expected(directory, old, paths, 3));
            // A file that git lists as added and that is absent on purpose opens as a removed file
            // does: an empty document that cannot be edited.
            ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
            uint32_t absent_index = INVALID_INDEX;
            for (uint32_t index = 0; index < shown.count; index += 1) {
                if (string_equals(shown.items[index].path, string_literal("docs/read.md"))) absent_index = index;
            }
            CHECK(absent_index != INVALID_INDEX && shown.items[absent_index].kind == GitChangeKind::Added);
            CHECK(project_git_open_changed_file(&app, project_index, absent_index, false));
            app_run_until_idle(&app);
            CHECK(app.documents[active_document()].document.size == 0 && run("text typed\nwait"));
            CHECK(app.documents[active_document()].document.size == 0 &&
                  !test_path_exists(path_in(directory, "docs/read.md")));
            save_frame("sparse-absent-added");
        } else {
            CHECK(sparse_index_changes_are_expected(directory, old, "docs/"));
        }
        // Files outside the cone that the user makes anyway: git examines them like any other.
        git(directory, "mkdir -p docs && echo mine > docs/read.md && echo other > docs/other.md");
        oracle_settle(project_index);
        if (kind == 0) {
            CHECK(oracle_project_is_expected(directory, ORACLE_HEAD, paths, 3));
            CHECK(oracle_project_is_expected(directory, old, paths, 3));
        } else {
            CHECK(sparse_index_changes_are_expected(directory, ORACLE_HEAD, "docs/"));
        }
        app_end();
    }
}

// A merge and a rebase that stopped at a conflict: the paths with unmerged entries are conflicted,
// and their tabs compare the text with its markers against the base like any other text.
static void test_unmerged_entries() {
    String directory = repository_with_branch("unmerged");
    git(directory, "git checkout -q -b theirs");
    write_numbered_lines(directory, "changes.txt", 40, 9, " theirs");
    write_file(directory, "theirs.txt", "theirs\n");
    git(directory, "git rm -q kept.txt");
    commit_all(directory, "theirs");
    git(directory, "git checkout -q main");
    write_numbered_lines(directory, "changes.txt", 40, 9, " ours");
    write_file(directory, "kept.txt", "kept\nchanged by us, removed by them\n");
    commit_all(directory, "ours");

    CHECK(test_git_status(&git_arena, directory, "git merge -q theirs") != 0);
    CHECK(!string_equals(git(directory, "git ls-files -u | wc -l | tr -d ' '"), string_literal("0")));
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const char *const paths[] = {"src/main.c", "theirs.txt"};
    CHECK(oracle_project_is_expected(directory, ORACLE_HEAD, paths, 2));
    CHECK(oracle_project_is_expected(directory, oracle_tip(GitRefKind::LocalBranch, "theirs"), paths, 2));
    CHECK(oracle_project_is_expected(directory, oracle_merge_base(GitRefKind::LocalBranch, "theirs"), paths, 2));
    CHECK(project_git_path_state(&app, project_index, string_literal("changes.txt"), &git_arena) ==
          ProjectGitPathState::Conflicted);
    CHECK(choose_base(project_index, ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""));
    uint32_t tab_index = open_file(directory, "changes.txt");
    CHECK(tab_matches_base(tab_index, directory, "HEAD", "changes.txt") && app.tabs[tab_index].diff.hunks.count > 0);
    save_frame("merge-conflict");
    // The user resolves the conflict in the editor and git is told: the path is modified.
    CHECK(run("key Command+A\ntext resolved\nkey Command+S\nwait"));
    git(directory, "git add changes.txt && git rm -q kept.txt");
    oracle_settle(project_index);
    CHECK(oracle_project_is_expected(directory, ORACLE_HEAD, paths, 2));
    git(directory, "git commit -q -m merged");
    oracle_settle(project_index);
    CHECK(oracle_project_is_expected(directory, ORACLE_HEAD, paths, 2));

    // A rebase of two commits onto theirs stops at the first.
    git(directory, "git checkout -q -b topic HEAD~1");
    write_file(directory, "src/main.c", "int main() {\n    return 4;\n}\n");
    commit_all(directory, "topic");
    oracle_settle(project_index);
    CHECK(test_git_status(&git_arena, directory, "git rebase -q theirs") != 0);
    CHECK(test_path_exists(path_in(directory, ".git/rebase-merge")) ||
          test_path_exists(path_in(directory, ".git/rebase-apply")));
    oracle_settle(project_index);
    CHECK(app.projects[project_index].git.head.is_detached);
    CHECK(oracle_project_is_expected(directory, ORACLE_HEAD, paths, 1));
    CHECK(oracle_project_is_expected(directory, oracle_merge_base(GitRefKind::LocalBranch, "main"), paths, 1));
    git(directory, "git rebase --abort");
    oracle_settle(project_index);
    CHECK(!app.projects[project_index].git.head.is_detached && oracle_project_is_expected(directory, ORACLE_HEAD, paths, 1));
    app_end();
}

// git is at work on the index: while index.lock is there the list shown stays and the status line
// says why; when the lock is gone the list is made again.
static void test_index_lock_and_rewrite() {
    String directory = repository_with_branch("locked");
    change_work_tree(directory, " changed");
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(project_is_expected(directory, ORACLE_HEAD));
    uint64_t generation = project_git_changed_files(&app, project_index).generation;
    git(directory, "touch .git/index.lock && echo more > more.txt");
    oracle_settle(project_index);
    CHECK(project_git_changed_files(&app, project_index).generation == generation && project_git->has_reported_list_lock);
    CHECK(message_is(
        "locked: the changed files are not current: git keeps its index locked (index.lock); they are listed again when "
        "that changes"));
    git(directory, "rm .git/index.lock");
    oracle_settle(project_index);
    CHECK(project_is_expected(directory, ORACLE_HEAD));

    // git rewrites the index over and over while the list is made over and over: every list that is
    // shown is one git would have reported for the index it was made from, so with the work tree
    // at rest the last one is what git reports.
    git(directory, "(for i in $(seq 1 40); do git update-index --index-version $((2 + i %% 3)); git add -A; "
                   "git reset -q; done; touch ../locked-done) >/dev/null 2>&1 & true");
    for (uint32_t round = 0; round < 40; round += 1) {
        project_git_request_changed_files(&app, project_index);
        app_run_until_idle(&app);
        CHECK(project_git->reported_list_result == GitResult::Ok);
    }
    git(directory, "while ! test -f ../locked-done; do sleep 0.1; done; git add added.txt");
    oracle_settle(project_index);
    CHECK(project_is_expected(directory, ORACLE_HEAD));
    printf("  %llu runs, %llu of them not current\n", (unsigned long long)project_git->list_run_count,
           (unsigned long long)project_git->list_stale_run_count);
    app_end();
}

// Many entries: one hundred thousand in the ordinary run of the optimized build, a million with
// CX_SOAK=1.
static void test_many_entries() {
    uint64_t count = getenv("CX_SOAK") != nullptr ? 1000000 : test_git_scale(100000, 5000);
    String directory = repository_create("entries", "");
    // Entries without files of their own: every path names the same blob, and the work tree holds
    // none of them, so the index is marked sparse-like by hand: all of them skip-worktree but a few.
    git(directory,
        "echo content > file.txt && blob=$(git hash-object -w file.txt) && "
        "awk -v blob=$blob -v count=%llu 'BEGIN { for (i = 0; i < count; i += 1) "
        "printf \"100644 %%s\\tdirectory%%03d/sub%%02d/file%%07d.txt\\n\", blob, i %% 500, i %% 37, i }' | "
        "git update-index --index-info && git add file.txt && git commit -q -m many",
        (unsigned long long)count);
    git(directory, "git ls-files | grep -v '^file.txt$' | git update-index --skip-worktree --stdin");
    git(directory, "mkdir -p directory001/sub01 && echo other > directory001/sub01/file0000001.txt && "
                   "git update-index --no-skip-worktree directory001/sub01/file0000001.txt && echo new > new.txt");
    write_file(directory, "file.txt", "content\nchanged\n");
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    uint64_t start_nanoseconds = time_now_nanoseconds();
    project_git_request_changed_files(&app, project_index);
    app_run_until_idle(&app);
    uint64_t elapsed_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    printf("  %llu entries: a run of the changed files takes %.0f ms\n", (unsigned long long)count + 1,
           (double)elapsed_nanoseconds / 1e6);
    const char *const paths[] = {"file.txt", "directory001/sub01/file0000001.txt", "new.txt"};
    CHECK(oracle_project_is_expected(directory, ORACLE_HEAD, paths, 3));
    CHECK(project_git_changed_files(&app, project_index).count == 3 && project_git->reported_list_result == GitResult::Ok);
    app_end();
}

int main() {
    project_git_tests_begin();
    test_versions_and_extensions();
    end_test("versions and extensions");
    test_split_index();
    end_test("split index");
    test_marked_entries();
    end_test("marked entries");
    test_sparse_checkout();
    end_test("sparse checkout");
    test_unmerged_entries();
    end_test("unmerged entries");
    test_index_lock_and_rewrite();
    end_test("index lock and rewrite");
    test_many_entries();
    end_test("many entries");
    project_git_tests_end();
    return test_finish("app_git_oracle_index");
}
