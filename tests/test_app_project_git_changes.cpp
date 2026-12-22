#include "test_app_project_git_fixture.h"

// What git commands change beside the editor: commits, checkouts, rebases, removed refs.

static const char *FILE_NAME = "notes.txt";
static const char *FIRST_TEXT = "alpha\nbeta\ngamma\ndelta\nepsilon\n";

static String repository_with_notes(const char *name, const char *init_options) {
    String directory = repository_create(name, init_options);
    write_file(directory, FILE_NAME, FIRST_TEXT);
    write_file(directory, "other.txt", "other\n");
    commit_all(directory, "first");
    return directory;
}

// A commit made beside the editor empties the hunks: noticed when the window gets the focus, and
// through the watch on the git directory without any event of the window.
static void test_commit_beside() {
    String directory = repository_with_notes("commit", "");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(run("key Down\ntext changed \nkey Command+S\nwait") && tab->diff.hunks.count == 1);
    CHECK(tab_hunks_equal_git_diff(tab_index, directory, "HEAD", FILE_NAME));
    uint64_t base_generation = app.projects[project_index].git.base_generation;

    commit_all(directory, "second");
    notice();
    CHECK(base_commit_is(project_index, directory, "HEAD") && base_files_are(project_index, directory, "HEAD"));
    CHECK(app.projects[project_index].git.base_generation == base_generation + 1);
    CHECK(tab->diff.hunks.count == 0 && tab_matches_base(tab_index, directory, "HEAD", FILE_NAME));
    CHECK(used_base_count() == 1 && used_diff_base_count() == 1);

    // A check that finds nothing new changes nothing.
    notice();
    CHECK(app.projects[project_index].git.base_generation == base_generation + 1);

    // The watch: nothing but the directory change tells the application.
    CHECK(run("text again \nkey Command+S\nwait") && tab->diff.hunks.count == 1);
    commit_all_reported(directory, "third");
    uint64_t start_nanoseconds = time_now_nanoseconds();
    for (uint32_t round = 0; round < WATCH_WAIT_ROUND_COUNT && tab->diff.hunks.count != 0; round += 1) pump_events(50);
    printf("  a commit beside the editor is followed %.0f ms after the watch reported it\n",
           (double)(time_now_nanoseconds() - start_nanoseconds) / 1e6);
    CHECK(tab->diff.hunks.count == 0 && base_commit_is(project_index, directory, "HEAD"));
    CHECK(tab_matches_base(tab_index, directory, "HEAD", FILE_NAME));
    CHECK(message_starts_with("saved "));
    app_end();
}

// An amended commit: the same tree keeps the files of the base, another tree replaces them.
static void test_amend() {
    String directory = repository_with_notes("amend", "");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(run("key Command+Down\ntext zeta\nkey Return\nkey Command+S\nwait") && tab->diff.hunks.count == 1);
    uint64_t base_generation = project_git->base_generation;
    uint32_t diff_base_index = tab->git.diff_base_index;

    git(directory, "git commit -q --amend -m 'first, said better'");
    notice();
    CHECK(base_commit_is(project_index, directory, "HEAD") && project_git->base_generation == base_generation);
    CHECK(tab->git.diff_base_index == diff_base_index && tab->diff.hunks.count == 1);
    CHECK(tab_hunks_equal_git_diff(tab_index, directory, "HEAD", FILE_NAME));

    git(directory, "git commit -q -a --amend -m 'first, with zeta'");
    notice();
    CHECK(base_commit_is(project_index, directory, "HEAD") && project_git->base_generation == base_generation + 1);
    CHECK(tab->diff.hunks.count == 0 && tab_matches_base(tab_index, directory, "HEAD", FILE_NAME));
    CHECK(used_base_count() == 1 && used_diff_base_count() == 1);
    app_end();
}

// A checkout of another branch while the file is open, without and with unsaved changes. Whether
// the document was loaded again or not, its hunks describe it against the new base.
static void test_checkout() {
    String directory = repository_with_notes("checkout", "");
    git(directory, "git checkout -q -b other");
    write_file(directory, FILE_NAME, "alpha\nBETA\ngamma\ndelta\nepsilon\nzeta\n");
    write_file(directory, "only-other.txt", "here\n");
    commit_all(directory, "other");
    git(directory, "git checkout -q main");

    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab->diff.hunks.count == 0 && tab_matches_base(tab_index, directory, "main", FILE_NAME));

    git(directory, "git checkout -q other");
    notice();
    CHECK(base_commit_is(project_index, directory, "other") && base_files_are(project_index, directory, "other"));
    CHECK(tab_matches_base(tab_index, directory, "other", FILE_NAME));
    // A file that only the other branch has: tracked there, absent from the base here.
    uint32_t only_tab_index = open_file(directory, "only-other.txt");
    CHECK(app.tabs[only_tab_index].diff.base_kind == DiffBaseKind::Present &&
          app.tabs[only_tab_index].diff.hunks.count == 0);
    CHECK(run("key Control+Tab\nwait") && app_active_tab(&app) == tab_index);

    CHECK(run("key Command+Down\ntext unsaved\nwait") && app_document_is_unsaved(&app, tab->document_index));
    CHECK(tab_matches_base(tab_index, directory, "other", FILE_NAME));
    git(directory, "git checkout -q main");
    notice();
    CHECK(base_commit_is(project_index, directory, "main") && tab_matches_base(tab_index, directory, "main", FILE_NAME));
    CHECK(app_document_is_unsaved(&app, tab->document_index) && tab->diff.hunks.count >= 1);
    CHECK(app.tabs[only_tab_index].diff.base_kind == DiffBaseKind::Absent && app.tabs[only_tab_index].diff.hunks.count == 1);
    CHECK(used_base_count() == 1 && used_diff_base_count() == 1);
    app_end();
}

static void test_rebase_and_detached_head() {
    String directory = repository_with_notes("rebase", "");
    git(directory, "git checkout -q -b topic");
    write_file(directory, "other.txt", "other, on topic\n");
    commit_all(directory, "topic");
    git(directory, "git checkout -q main");
    write_file(directory, FILE_NAME, "alpha\nbeta\ngamma, on main\ndelta\nepsilon\n");
    commit_all(directory, "main moves");
    git(directory, "git checkout -q topic");

    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(run("key Down\ntext typed \nwait") && tab->diff.hunks.count == 1);

    git(directory, "git rebase -q main");
    notice();
    CHECK(base_commit_is(project_index, directory, "HEAD") && base_files_are(project_index, directory, "topic"));
    CHECK(tab_matches_base(tab_index, directory, "HEAD", FILE_NAME));

    git(directory, "git checkout -q --detach HEAD~1");
    notice();
    CHECK(base_commit_is(project_index, directory, "main") && tab_matches_base(tab_index, directory, "main", FILE_NAME));
    git(directory, "git checkout -q --detach HEAD~1");
    notice();
    CHECK(base_commit_is(project_index, directory, "main~1") && !project_git->is_head_unborn);
    CHECK(tab_matches_base(tab_index, directory, "main~1", FILE_NAME));
    app_end();
}

// The first commit of a repository, made beside the editor: files that were absent from the base
// are in it now.
static void test_first_commit() {
    String directory = repository_create("first-commit", "");
    write_file(directory, FILE_NAME, FIRST_TEXT);
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab->diff.base_kind == DiffBaseKind::Absent && tab->diff.hunks.count == 1);
    CHECK(tab->diff.hunks.items[0].document_line_count == 6 && project_git_tab_diff_base(&app, tab_index) == nullptr);
    CHECK(run("key Command+Down\ntext zeta\nwait") && tab->diff.hunks.count == 1);

    commit_all(directory, "first");
    notice();
    CHECK(base_commit_is(project_index, directory, "HEAD") && tab->diff.base_kind == DiffBaseKind::Present);
    CHECK(tab->diff.hunks.count == 1 && tab_matches_base(tab_index, directory, "HEAD", FILE_NAME));
    app_end();
}

// After `git gc` the refs are packed and the objects are in a pack; what was read from loose
// files is found again, and so is what was never read before.
static void test_packed() {
    String directory = repository_with_notes("packed", "");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    uint32_t tab_index = open_file(directory, FILE_NAME);
    uint64_t base_generation = project_git->base_generation;
    git(directory, "git gc -q --prune=now && git pack-refs --all");
    CHECK(!test_path_exists(path_in(directory, ".git/refs/heads/main")));
    notice();
    CHECK(base_commit_is(project_index, directory, "HEAD") && project_git->base_generation == base_generation);
    uint32_t other_tab_index = open_file(directory, "other.txt");
    CHECK(app.tabs[other_tab_index].diff.base_kind == DiffBaseKind::Present &&
          app.tabs[other_tab_index].diff.hunks.count == 0);
    CHECK(tab_matches_base(other_tab_index, directory, "HEAD", "other.txt"));

    write_file(directory, "other.txt", "other\nmore\n");
    write_file(directory, FILE_NAME, "alpha\nbeta\n");
    commit_all(directory, "second");
    git(directory, "git gc -q --prune=now");
    notice();
    CHECK(base_commit_is(project_index, directory, "HEAD") && base_files_are(project_index, directory, "HEAD"));
    CHECK(tab_matches_base(tab_index, directory, "HEAD", FILE_NAME));
    CHECK(tab_matches_base(other_tab_index, directory, "HEAD", "other.txt"));
    // Both files changed on disk and were loaded again: they are what the new commit holds.
    CHECK(message_starts_with("reloaded ") && app.tabs[tab_index].diff.hunks.count == 0 &&
          app.tabs[other_tab_index].diff.hunks.count == 0);
    app_end();
}

// A linked work tree: its git directory lies outside the project, below the common directory of
// the main work tree, and the part watches it itself.
static void test_linked_work_tree() {
    String main_directory = repository_with_notes("linked-main", "");
    git(main_directory, "git worktree add -q ../linked-tree -b side");
    String directory = {};
    CHECK(file_path_resolve(test_path(&files, "linked-tree"), &git_arena, &directory) == FileResult::Ok);
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    const GitRepository *repository = project_repository(project_index);
    CHECK(repository != nullptr && string_equals(repository->work_tree_path, directory));
    CHECK(repository != nullptr && string_equals(repository->common_directory_path, path_in(main_directory, ".git")));
    CHECK(repository != nullptr && !string_equals(repository->git_directory_path, repository->common_directory_path));
    // One watch, on the common directory, covers both.
    CHECK(project_git->watch_ids[0] != INVALID_INDEX && project_git->watch_ids[1] == INVALID_INDEX);

    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(run("key Down\ntext linked \nkey Command+S\nwait") && tab->diff.hunks.count == 1);
    CHECK(tab_hunks_equal_git_diff(tab_index, directory, "HEAD", FILE_NAME));
    commit_all(directory, "on side");
    // What the watch reports is told here, without the wait for the system.
    platform_test_add_watch_change(project_git->watch_ids[0], string_literal("refs/heads"), false);
    for (uint32_t round = 0; round < WATCH_WAIT_ROUND_COUNT && tab->diff.hunks.count != 0; round += 1) pump_events(50);
    CHECK(tab->diff.hunks.count == 0 && base_commit_is(project_index, directory, "side"));

    // A commit in the main work tree moves another branch: this project keeps its base.
    uint64_t base_generation = project_git->base_generation;
    write_file(main_directory, "other.txt", "other, on main\n");
    commit_all_reported(main_directory, "on main");
    app_run_platform_frame(0.0);
    app_run_until_idle(&app);
    CHECK(project_git->base_generation == base_generation && base_commit_is(project_index, directory, "side"));
    notice();
    CHECK(project_git->base_generation == base_generation && base_commit_is(project_index, directory, "side"));
    CHECK(message_starts_with("saved "));
    app_end();
}

// The git directory is removed while the editor runs, and a repository is made again later.
static void test_git_directory_removed() {
    String directory = repository_with_notes("removed", "");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(run("key Down\ntext kept \nwait") && tab->diff.hunks.count == 1);

    git(directory, "rm -rf .git");
    uint64_t start_nanoseconds = time_now_nanoseconds();
    notice();
    printf("  a removed git directory is noticed and let go of in %.1f ms\n",
           (double)(time_now_nanoseconds() - start_nanoseconds) / 1e6);
    CHECK(project_git->repository_state == ProjectGitRepositoryState::Absent && project_git->base_index == INVALID_INDEX);
    CHECK(tab->diff.base_kind == DiffBaseKind::None && project_git_tab_diff_base(&app, tab_index) == nullptr);
    CHECK(message_is("removed: no diff, the repository is gone") && app.status_line.message_kind == MessageKind::Warning);
    CHECK(used_repository_count() == 0 && used_base_count() == 0 && used_diff_base_count() == 0);
    // Said once, however often the project looks for its repository again.
    status_line_set_message(&app, MessageKind::Information, string_literal(""));
    notice();
    notice();
    CHECK(message_is("") && project_git->repository_state == ProjectGitRepositoryState::Absent);
    CHECK(run("text and typed \nwait") && tab->diff.base_kind == DiffBaseKind::None);

    git(directory, "git init -q -b main . && git add -A && git commit -q -m again");
    notice();
    CHECK(project_git->repository_state == ProjectGitRepositoryState::Open &&
          base_commit_is(project_index, directory, "HEAD"));
    CHECK(tab->diff.base_kind == DiffBaseKind::Present && tab->diff.hunks.count == 1);
    CHECK(tab_matches_base(tab_index, directory, "HEAD", FILE_NAME) && message_is(""));

    // Removed while jobs of the repository run: every count comes back to zero.
    for (uint32_t round = 0; round < 4; round += 1) {
        git(directory, "mv .git gone");
        project_git_request_check(&app, project_index);
        app_run_frame(&app, nullptr, 0);
        git(directory, "mv gone .git");
        project_git_request_check(&app, project_index);
        for (uint32_t frame = 0; frame < round; frame += 1) app_run_frame(&app, nullptr, 0);
        notice();
        CHECK(project_git->repository_state == ProjectGitRepositoryState::Open && tab->diff.hunks.count == 1);
        CHECK(used_repository_count() == 1 && used_base_count() == 1 && used_diff_base_count() == 1);
    }
    app_end();
}

// A branch or a tag as the base, at its tip and at its merge base with HEAD; the ref moves, is
// removed and comes back beside the editor.
static void test_ref_as_base() {
    String directory = repository_with_notes("refs", "");
    git(directory, "git tag -a v1 -m 'version one'");
    git(directory, "git checkout -q -b feature");
    write_file(directory, FILE_NAME, "alpha\nbeta\ngamma\ndelta, on feature\nepsilon\n");
    commit_all(directory, "feature");
    git(directory, "git checkout -q main");
    write_file(directory, FILE_NAME, "alpha, on main\nbeta\ngamma\ndelta\nepsilon\n");
    commit_all(directory, "main moves");
    git(directory, "git checkout -q feature");
    git(directory, "git remote add far ../amend && git fetch -q far");

    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab->diff.hunks.count == 0 && base_commit_is(project_index, directory, "feature"));

    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::LocalBranch, "main"));
    CHECK(base_commit_is(project_index, directory, "main") && base_files_are(project_index, directory, "main"));
    CHECK(tab->diff.hunks.count == 2 && tab_matches_base(tab_index, directory, "main", FILE_NAME));
    CHECK(tab_hunks_equal_git_diff(tab_index, directory, "main", FILE_NAME));

    CHECK(choose_base(project_index, ProjectGitBaseKind::MergeBase, GitRefKind::LocalBranch, "main"));
    String merge_base = git(directory, "git merge-base HEAD main");
    CHECK(git_object_id_equals(project_git->base_commit_id, test_git_id(merge_base, GIT_SHA1_SIZE)));
    CHECK(base_commit_is(project_index, directory, "v1") && tab->diff.hunks.count == 1);
    CHECK(tab_hunks_equal_git_diff(tab_index, directory, "main...HEAD", FILE_NAME));

    // An annotated tag leads to its commit.
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "v1"));
    CHECK(base_commit_is(project_index, directory, "v1") && tab_matches_base(tab_index, directory, "v1", FILE_NAME));

    // A branch of a remote with another history: a base at its tip, none at the merge base.
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::RemoteBranch, "far/main"));
    CHECK(base_commit_is(project_index, directory, "far/main") &&
          tab_matches_base(tab_index, directory, "far/main", FILE_NAME));
    CHECK(choose_base(project_index, ProjectGitBaseKind::MergeBase, GitRefKind::RemoteBranch, "far/main"));
    CHECK(project_git->base_state == ProjectGitBaseState::Failed &&
          project_git->problem == ProjectGitProblem::NoCommonCommit);
    CHECK(message_is("refs: no diff, the base ref and HEAD share no commit") && tab->diff.base_kind == DiffBaseKind::None);
    CHECK(used_base_count() == 0 && used_diff_base_count() == 0);

    // Choices that name nothing are refused and change nothing.
    CHECK(!choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::LocalBranch, ""));
    CHECK(project_git->base_choice.kind == ProjectGitBaseKind::MergeBase);

    // The base ref moves beside the editor.
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::LocalBranch, "main"));
    CHECK(tab->diff.hunks.count == 2 && message_is("refs: no diff, the base ref and HEAD share no commit"));
    String moved = git(directory, "git commit-tree -p main -m moved feature^{tree}");
    git(directory, "git update-ref refs/heads/main %.*s", (int)moved.size, (const char *)moved.data);
    notice();
    CHECK(base_commit_is(project_index, directory, "main") && tab->diff.hunks.count == 0);

    // The base ref is removed, said once, and comes back.
    git(directory, "git branch -q -D main");
    notice();
    CHECK(project_git->base_state == ProjectGitBaseState::Failed && project_git->problem == ProjectGitProblem::RefGone);
    CHECK(message_is("refs: no diff, the base ref no longer exists; choose another base"));
    CHECK(app.status_line.message_kind == MessageKind::Warning && tab->diff.base_kind == DiffBaseKind::None);
    CHECK(project_git_tab_diff_base(&app, tab_index) == nullptr && used_diff_base_count() == 0);
    status_line_set_message(&app, MessageKind::Information, string_literal(""));
    notice();
    CHECK(message_is("") && project_git->base_state == ProjectGitBaseState::Failed);
    CHECK(run("text typed \nwait") && tab->diff.base_kind == DiffBaseKind::None);
    git(directory, "git branch -q main v1");
    notice();
    CHECK(base_commit_is(project_index, directory, "v1") && tab->diff.base_kind == DiffBaseKind::Present);
    CHECK(tab_matches_base(tab_index, directory, "v1", FILE_NAME));

    // A ref that never existed, and back to HEAD.
    CHECK(choose_base(project_index, ProjectGitBaseKind::MergeBase, GitRefKind::Tag, "no-such-tag"));
    CHECK(project_git->problem == ProjectGitProblem::RefGone && tab->diff.base_kind == DiffBaseKind::None);
    CHECK(choose_base(project_index, ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""));
    CHECK(base_commit_is(project_index, directory, "HEAD") && tab_matches_base(tab_index, directory, "HEAD", FILE_NAME));
    CHECK(project_git->problem == ProjectGitProblem::None && tab->diff.hunks.count == 1);
    app_end();
}

// One file open in two projects with different bases: one document, two tabs, each with the hunks
// against the base of its project.
static void test_two_projects() {
    String directory = repository_create("two", "");
    CHECK(mkdir(test_c_string(path_in(directory, "inner")), 0755) == 0);
    write_file(directory, "inner/shared.txt", "one\ntwo\nthree\n");
    commit_all(directory, "first");
    git(directory, "git tag start");
    write_file(directory, "inner/shared.txt", "one\ntwo\nthree\nfour\n");
    commit_all(directory, "second");
    String inner = path_in(directory, "inner");
    String paths[2] = {directory, inner};
    app_begin(800, 480, 2.0f, paths, 2);
    uint32_t outer_index = project_of(directory);
    uint32_t inner_index = project_of(inner);
    CHECK(choose_base(outer_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "start"));
    String path = path_in(directory, "inner/shared.txt");
    uint32_t outer_tab_index = tab_open(&app, outer_index, path);
    uint32_t inner_tab_index = tab_open(&app, inner_index, path);
    app_run_until_idle(&app);
    const Tab *outer_tab = &app.tabs[outer_tab_index];
    const Tab *inner_tab = &app.tabs[inner_tab_index];
    CHECK(outer_tab->document_index == inner_tab->document_index && used_diff_base_count() == 2);
    CHECK(outer_tab->diff.hunks.count == 1 && tab_matches_base(outer_tab_index, directory, "start", "inner/shared.txt"));
    CHECK(inner_tab->diff.hunks.count == 0 && tab_matches_base(inner_tab_index, directory, "HEAD", "inner/shared.txt"));

    // Typed in the inner tab; the outer one catches up when it is shown.
    CHECK(app_active_tab(&app) == inner_tab_index && run("text typed \nwait"));
    CHECK(inner_tab->diff.hunks.count == 1 && tab_matches_base(inner_tab_index, directory, "HEAD", "inner/shared.txt"));
    tab_select(&app, outer_tab_index);
    CHECK(run("wait") && outer_tab->diff.hunks.count == 2);
    CHECK(tab_matches_base(outer_tab_index, directory, "start", "inner/shared.txt"));
    CHECK(run("key Command+S\nwait") && tab_hunks_equal_git_diff(outer_tab_index, directory, "start", "inner/shared.txt"));
    tab_select(&app, inner_tab_index);
    CHECK(run("wait") && tab_hunks_equal_git_diff(inner_tab_index, directory, "HEAD", "inner/shared.txt"));

    // One project closes: the other keeps its tab, its base and its hunks.
    CHECK(project_close(&app, outer_index));
    app_run_until_idle(&app);
    CHECK(used_diff_base_count() == 1 && used_base_count() == 1 && used_repository_count() == 1);
    CHECK(tab_matches_base(inner_tab_index, directory, "HEAD", "inner/shared.txt"));
    app_end();
}

// No watch is left for the git directory: said once, and the focus still notices what git does.
static void test_without_watch() {
    String directory = repository_with_notes("unwatched", "");
    app_begin(800, 480, 2.0f, nullptr, 0);
    uint32_t watch_ids[PLATFORM_WATCH_LIMIT];
    uint32_t watch_count = 0;
    while (watch_count < PLATFORM_WATCH_LIMIT) {
        uint32_t watch_id = platform_watch_directory(files.directory);
        if (watch_id == INVALID_INDEX) break;
        watch_ids[watch_count] = watch_id;
        watch_count += 1;
    }
    open_path(directory);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(project_git->repository_state == ProjectGitRepositoryState::Open && project_git->has_reported_watch);
    CHECK(project_git->watch_ids[0] == INVALID_INDEX && project_git->watch_ids[1] == INVALID_INDEX);
    // The files of the project are not watched either, and that warning weighs more than the note.
    CHECK(message_starts_with("changes in ") && app.status_line.message_kind == MessageKind::Warning);
    status_line_set_message(&app, MessageKind::Information, string_literal(""));

    uint32_t tab_index = open_file(directory, FILE_NAME);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(run("text typed \nkey Command+S\nwait") && tab->diff.hunks.count == 1);
    commit_all(directory, "second");
    notice();
    CHECK(tab->diff.hunks.count == 0 && base_commit_is(project_index, directory, "HEAD"));
    CHECK(message_starts_with("saved "));

    // One watch is left: a project inside the work tree takes it, and the git directory above
    // the project has none, which the note says.
    String inner = path_in(directory, "inner");
    CHECK(mkdir(test_c_string(inner), 0755) == 0 && watch_count > 0);
    watch_count -= 1;
    platform_unwatch_directory(watch_ids[watch_count]);
    open_path(inner);
    uint32_t inner_index = project_of(inner);
    CHECK(inner_index != INVALID_INDEX && app.projects[inner_index].watch_id != INVALID_INDEX);
    CHECK(app.projects[inner_index].git.has_reported_watch);
    CHECK(message_is("inner: the git directory cannot be watched: what git commands change is noticed every few "
                     "seconds and when the window gets the focus"));
    CHECK(app.status_line.message_kind == MessageKind::Information);
    for (uint32_t index = 0; index < watch_count; index += 1) platform_unwatch_directory(watch_ids[index]);
    app_end();
}

int main() {
    project_git_tests_begin();

    test_commit_beside();
    end_test("commit_beside");

    test_amend();
    end_test("amend");
    test_checkout();
    end_test("checkout");
    test_rebase_and_detached_head();
    end_test("rebase_and_detached_head");
    test_first_commit();
    end_test("first_commit");
    test_packed();
    end_test("packed");

    test_linked_work_tree();
    end_test("linked_work_tree");
    test_git_directory_removed();
    end_test("git_directory_removed");

    test_ref_as_base();
    end_test("ref_as_base");
    test_two_projects();
    end_test("two_projects");

    test_without_watch();
    end_test("without_watch");

    project_git_tests_end();
    return test_finish("app_project_git_changes");
}
