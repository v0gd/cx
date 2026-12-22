#include <mach-o/dyld.h>

#include "test_app_git_oracle.h"
#include "test_app_project_git_model.h"

// What the editor never does with a repository: write below a git directory or take a lock there,
// need to write there, follow a symbolic link out of the work tree, start a program.

constexpr uint32_t KEPT_DIRECTORY_LIMIT = 3;

struct Shape {
    const char *name;
    String project;
    // Where git keeps the repository: nothing at or below these changes while the editor is used.
    String kept[KEPT_DIRECTORY_LIMIT];
    uint32_t kept_count;
    // The project directory is the top of its work tree, which is what project_is_expected compares.
    bool is_top;
};

static Arena listing_arenas[2];

// The listing of everything git keeps of the shape, in listing_arenas[arena_index].
static String shape_listing(const Shape *shape, uint32_t arena_index) {
    Arena *arena = &listing_arenas[arena_index];
    if (arena->memory == nullptr) *arena = arena_create(MODEL_LISTING_CAPACITY + 4096);
    arena_rewind(arena, 0);
    StringBuilder listing = string_builder_create(MODEL_LISTING_CAPACITY, arena);
    ASSERT(listing.data != nullptr);
    uint64_t used_size = git_arena.used_size;
    for (uint32_t index = 0; index < shape->kept_count; index += 1) model_list_directory(shape->kept[index], &listing);
    CHECK(!listing.is_truncated);
    arena_rewind(&git_arena, used_size);
    return string_builder_string(&listing);
}

static String resolved(const char *name) {
    String path = {};
    CHECK(file_path_resolve(test_path(&files, name), &git_arena, &path) == FileResult::Ok);
    return path;
}

// Three commits, a branch and a tag at the first, objects in a pack and in files of their own,
// packed and loose refs, a stash, and the changes of change_work_tree on top.
static void history_create(String directory) {
    commit_first(directory);
    git(directory, "git config gc.auto 0 && git branch old && git tag -a -m v1 v1");
    write_numbered_lines(directory, "changes.txt", 40, 11, " second");
    commit_all(directory, "second");
    git(directory, "git gc -q --prune=now");
    write_file(directory, "kept.txt", "kept\nthird\n");
    commit_all(directory, "third");
    write_file(directory, "kept.txt", "kept\nthird\nstashed\n");
    git(directory, "git stash -q");
    change_work_tree(directory, " changed");
}

// What a user does with a project, without anything git would be asked for by this test: every
// kind of base, the tabs, the base picker, the changed files, an edit that is saved, a file that
// changes beside the editor, the window losing and getting the focus.
static void editor_is_used(const Shape *shape) {
    uint32_t project_index = project_of(shape->project);
    CHECK(project_index != INVALID_INDEX && project_repository(project_index) != nullptr);
    if (project_index == INVALID_INDEX) return;
    const char *first_name = shape->is_top ? "changes.txt" : "main.c";
    uint32_t tab_index = open_file(shape->project, first_name);
    if (shape->is_top) open_file(shape->project, "kept.txt");
    const OracleBase bases[] = {oracle_tip(GitRefKind::LocalBranch, "old"),
                                oracle_merge_base(GitRefKind::LocalBranch, "old"), oracle_tip(GitRefKind::Tag, "v1"),
                                ORACLE_HEAD};
    for (const OracleBase &base : bases) {
        CHECK(choose_base(project_index, base.kind, base.ref_kind, base.ref_name));
        oracle_settle(project_index);
        CHECK(app.projects[project_index].git.base_state == ProjectGitBaseState::Resolved);
        CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Present && app.tabs[tab_index].diff.has_hunks);
        project_git_request_changed_files(&app, project_index);
        notice();
        CHECK(project_git_changed_files(&app, project_index).generation != 0);
    }
    CHECK(run("key Shift+Command+B\nwait") && app.git_tables.base_picker.is_open);
    CHECK(app.git_tables.base_picker.ref_count >= 2);
    CHECK(run("text ol\nwait\nkey Escape\nwait") && !app.git_tables.base_picker.is_open);
    CHECK(run("key Command+Down\ntext typed in the editor\nkey Return\nkey Command+S\nwait"));
    CHECK(!app_document_is_unsaved(&app, app.tabs[tab_index].document_index));
    write_file(shape->project, "beside.txt", "written beside the editor\n");
    oracle_settle(project_index);
    for (uint32_t round = 0; round < 3; round += 1) {
        project_git_request_check(&app, project_index);
        app_run_until_idle(&app);
    }
    CHECK(run("wait") && status_has_item("base: HEAD"));
}

static bool bases_are_expected(String directory) {
    bool is_equal = project_is_expected(directory, ORACLE_HEAD);
    is_equal = project_is_expected(directory, oracle_tip(GitRefKind::LocalBranch, "old")) && is_equal;
    return project_is_expected(directory, oracle_merge_base(GitRefKind::Tag, "v1")) && is_equal;
}

static void set_writable(const Shape *shape, bool is_writable) {
    for (uint32_t index = 0; index < shape->kept_count; index += 1) {
        git(files.directory, "chmod -R %s '%s'", is_writable ? "u+w" : "a-w", test_c_string(shape->kept[index]));
    }
}

static void test_shape(const Shape *shape) {
    for (uint32_t is_read_only = 0; is_read_only < 2; is_read_only += 1) {
        char step[128];
        snprintf(step, sizeof(step), "the use of %s%s", shape->name, is_read_only != 0 ? ", read-only" : "");
        if (is_read_only != 0) {
            set_writable(shape, false);
            CHECK(test_git_status(&git_arena, shape->kept[0], "test -d . && touch probe 2>/dev/null") != 0);
        }
        String before = shape_listing(shape, 0);
        String project = shape->project;
        app_begin(900, 500, 2.0f, &project, 1);
        editor_is_used(shape);
        CHECK(model_listings_equal(before, shape_listing(shape, 1), step));
        // Not writing is no excuse for being wrong: what is shown is what git says. The git
        // program refreshes its index where it can, so the listing is not compared across this.
        if (shape->is_top) CHECK(bases_are_expected(project));
        if (is_read_only != 0) before = shape_listing(shape, 0);
        app_end();
        if (is_read_only != 0) {
            CHECK(model_listings_equal(before, shape_listing(shape, 1), "the end of the application"));
            set_writable(shape, true);
        }
    }
    end_test(shape->name);
}

static void test_git_directories_are_untouched() {
    Shape plain = {};
    plain.name = "a repository";
    plain.project = repository_create("plain", "");
    history_create(plain.project);
    plain.kept[0] = path_in(plain.project, ".git");
    plain.kept_count = 1;
    plain.is_top = true;
    test_shape(&plain);

    // The same repository from a directory below the top of its work tree.
    Shape below = plain;
    below.name = "a directory below the top";
    below.project = path_in(plain.project, "src");
    below.is_top = false;
    test_shape(&below);

    // A linked work tree: its git directory lies in that of the main work tree.
    Shape linked = {};
    linked.name = "a linked work tree";
    String main_tree = repository_create("main-tree", "");
    history_create(main_tree);
    git(main_tree, "git worktree add -q ../linked old && git -C ../linked checkout -q -b linked-branch");
    linked.project = resolved("linked");
    write_file(linked.project, "kept.txt", "kept\nin the linked work tree\n");
    commit_all(linked.project, "linked");
    change_work_tree(linked.project, " linked");
    linked.kept[0] = path_in(main_tree, ".git");
    linked.kept[1] = path_in(linked.project, ".git");
    linked.kept_count = 2;
    linked.is_top = true;
    test_shape(&linked);

    // A git directory beside the work tree, named by a ".git" file.
    Shape separate = {};
    separate.name = "a git directory elsewhere";
    git(files.directory, "git init -q -b main --separate-git-dir elsewhere.git separate && test -f separate/.git");
    separate.project = resolved("separate");
    history_create(separate.project);
    separate.kept[0] = resolved("elsewhere.git");
    separate.kept[1] = path_in(separate.project, ".git");
    separate.kept_count = 2;
    separate.is_top = true;
    test_shape(&separate);

    // A submodule: its git directory lies in that of the repository around it.
    Shape submodule = {};
    submodule.name = "a submodule";
    String inner_origin = repository_create("inner-origin", "");
    history_create(inner_origin);
    String outer = repository_create("outer", "");
    history_create(outer);
    git(outer, "git -c protocol.file.allow=always submodule --quiet add '%s' inner && git commit -q -m submodule",
        test_c_string(inner_origin));
    submodule.project = path_in(outer, "inner");
    git(submodule.project, "git config gc.auto 0 && git branch old origin/old");
    change_work_tree(submodule.project, " inner");
    submodule.kept[0] = path_in(outer, ".git");
    submodule.kept[1] = path_in(submodule.project, ".git");
    submodule.kept[2] = path_in(inner_origin, ".git");
    submodule.kept_count = 3;
    submodule.is_top = true;
    test_shape(&submodule);

    // Objects borrowed from another repository, which is as little the editor's to write.
    Shape borrowed = {};
    borrowed.name = "a repository with alternates";
    String lender = repository_create("lender", "");
    history_create(lender);
    git(files.directory, "git clone -q --shared lender borrowed && test -s borrowed/.git/objects/info/alternates");
    borrowed.project = resolved("borrowed");
    git(borrowed.project, "git config gc.auto 0 && git branch old origin/old");
    write_file(borrowed.project, "kept.txt", "kept\nthird\nfourth\n");
    commit_all(borrowed.project, "fourth");
    change_work_tree(borrowed.project, " borrowed");
    borrowed.kept[0] = path_in(borrowed.project, ".git");
    borrowed.kept[1] = path_in(lender, ".git");
    borrowed.kept_count = 2;
    borrowed.is_top = true;
    test_shape(&borrowed);

    // A merge that stopped at a conflict, and the lock git left behind when it was killed: the
    // editor waits for the lock to go and neither removes it nor takes it.
    Shape merging = {};
    merging.name = "a merge with a conflict and a lock left behind";
    merging.project = repository_create("merging", "");
    history_create(merging.project);
    git(merging.project, "git stash -q -u && git checkout -q -b theirs old");
    write_numbered_lines(merging.project, "changes.txt", 40, 11, " theirs");
    commit_all(merging.project, "theirs");
    git(merging.project, "git checkout -q main");
    CHECK(test_git_status(&git_arena, merging.project, "git merge -q theirs") != 0);
    git(merging.project, "test -f .git/MERGE_HEAD && : > .git/index.lock");
    merging.kept[0] = path_in(merging.project, ".git");
    merging.kept_count = 1;
    merging.is_top = false;
    String before = shape_listing(&merging, 0);
    app_begin(900, 500, 2.0f, &merging.project, 1);
    uint32_t project_index = project_of(merging.project);
    uint32_t tab_index = open_file(merging.project, "changes.txt");
    for (uint32_t round = 0; round < 3; round += 1) {
        project_git_request_changed_files(&app, project_index);
        oracle_settle(project_index);
    }
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Present && app.tabs[tab_index].diff.hunks.count > 0);
    CHECK(run("key Command+A\ntext resolved\nkey Return\nkey Command+S\nwait"));
    oracle_settle(project_index);
    CHECK(model_listings_equal(before, shape_listing(&merging, 1), "a merge with a lock left behind"));
    app_end();
    CHECK(model_listings_equal(before, shape_listing(&merging, 1), "the end of the application"));
    end_test(merging.name);
}

// True when no entry of the project's file index and no changed file that is on disk lies below
// `link`, a path relative to the project directory, and the index holds the link as one.
static bool link_is_not_followed(uint32_t project_index, const char *link) {
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    uint32_t entry_index = project_file_index_find(index, string_from_c_string(link));
    bool is_right = entry_index != INVALID_INDEX && index->entries[entry_index].kind == ProjectFileKind::SymbolicLink &&
                    index->entries[entry_index].end_index == entry_index + 1;
    char prefix[256];
    snprintf(prefix, sizeof(prefix), "%s/", link);
    ProjectGitChangedFiles changed = project_git_changed_files(&app, project_index);
    for (uint32_t item = 0; item < changed.count; item += 1) {
        // A tracked path that the link stands in the way of is removed; anything else was found behind the link.
        if (string_starts_with(changed.items[item].path, string_from_c_string(prefix)) &&
            changed.items[item].kind != GitChangeKind::Removed) {
            fprintf(stderr, "a changed file below the link %s: %.*s\n", link, (int)changed.items[item].path.size,
                    (const char *)changed.items[item].path.data);
            is_right = false;
        }
    }
    if (!is_right) fprintf(stderr, "the link %s is not an entry without entries below it\n", link);
    return is_right;
}

// Symbolic links that lead out of the work tree, to the work tree itself and to the directory
// around it: the lists hold the links and nothing that lies behind them, as the git program does.
static void test_links_are_not_followed() {
    String directory = repository_create("links", "");
    commit_first(directory);
    git(directory, "mkdir docs && echo tracked > docs/readme.txt && ln -s kept.txt tracked-link && git add -A && "
                   "git commit -q -m links && git branch old HEAD~1");
    git(files.directory,
        "mkdir -p outside/deep && echo outside > outside/secret.txt && echo deep > outside/deep/deep.txt && "
        "echo tracked > outside/readme.txt && printf '*.txt\\n' > outside/rules");
    git(directory, "ln -s ../outside link-out && ln -s ../../outside src/link-out && ln -s . loop && ln -s .. around && "
                   "ln -s ../outside/secret.txt link-to-file && ln -s nowhere dangling && "
                   // What was a directory of tracked files is a link out, and a tracked link leads out.
                   "rm -r docs && ln -s ../outside docs && rm tracked-link && ln -s ../outside tracked-link");
    change_work_tree(directory, " changed");
    String outside_before = model_listing(resolved("outside"), &listing_arenas[0]);

    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const OracleBase bases[] = {ORACLE_HEAD, oracle_tip(GitRefKind::LocalBranch, "old")};
    for (const OracleBase &base : bases) {
        CHECK(project_is_expected(directory, base));
        const char *const links[] = {"link-out",     "src/link-out", "loop", "around",
                                     "link-to-file", "dangling",     "docs", "tracked-link"};
        for (const char *link : links) CHECK(link_is_not_followed(project_index, link));
    }
    // The rules of a .gitignore that is a link are not read, as git does not read them.
    git(directory, "rm .gitignore && ln -s ../outside/rules .gitignore");
    oracle_settle(project_index);
    CHECK(project_is_expected(directory, ORACLE_HEAD));
    app_end();
    CHECK(model_listings_equal(outside_before, model_listing(resolved("outside"), &listing_arenas[1]),
                               "the listing of links"));
}

// The program imports nothing that starts another program, so it runs no git and no hook, filter,
// pager or editor that a repository names.
static void test_no_program_is_started() {
    char own_path[4096];
    uint32_t own_path_size = sizeof(own_path);
    CHECK(_NSGetExecutablePath(own_path, &own_path_size) == 0);
    String program =
        path_join(path_directory(string_from_c_string(own_path)), string_literal("cx.app/Contents/MacOS/cx"), &git_arena);
    CHECK(test_path_exists(program));
    String all = git(files.directory, "nm -u '%s' | wc -l | tr -d ' '", test_c_string(program));
    uint64_t symbol_count = 0;
    CHECK(string_parse_uint64(all, &symbol_count) && symbol_count > 100);
    String found = git(files.directory,
                       "nm -u '%s' | grep -E '^_(fork|vfork|forkpty|daemon|execl|execle|execlp|execv|execve|execvp|execvP|"
                       "posix_spawn|posix_spawnp|system|popen|wordexp|dlopen|NSCreateObjectFileImageFromFile)$|"
                       "NSTask|NSWorkspace|NSAppleScript|NSUserScriptTask|NSXPCConnection|LSOpen|SMJob|"
                       "AuthorizationExecute' || true",
                       test_c_string(program));
    CHECK(found.size == 0);
    if (found.size != 0) fprintf(stderr, "the program imports: %.*s\n", (int)found.size, (const char *)found.data);
}

int main() {
    platform_test_silence_watches(true);
    project_git_tests_begin();
    test_no_program_is_started();
    test_git_directories_are_untouched();
    test_links_are_not_followed();
    end_test("links are not followed");
    project_git_tests_end();
    return test_finish("app_git_oracle_untouched");
}
