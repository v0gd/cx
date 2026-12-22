#include "git/git_ignore.h"
#include "test_app_git_oracle.h"

// Ignore rules through the application: the untracked files of the Changes tree are those of
// `git status`, and the entries the Files tree shows as ignored are those of `git check-ignore`.

// True when every entry of the Files tree below the project directory is ignored exactly when
// `git check-ignore --no-index` names it. Entries below an ignored directory are not in the tree.
static bool files_tree_is_expected(String directory) {
    uint32_t project_index = project_of(directory);
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    uint64_t used_size = git_arena.used_size;
    String ignored = git_bytes(directory,
                               "find . -mindepth 1 -not -path './.git' -not -path './.git/*' -print0 | sed 's|\\./||g' | "
                               "git check-ignore --no-index --stdin -z",
                               16ull << 20);
    String all = git_bytes(
        directory, "find . -mindepth 1 -not -path './.git' -not -path './.git/*' -print0 | sed 's|\\./||g'", 16ull << 20);
    bool is_equal = true;
    uint32_t checked_count = 0;
    for (uint64_t offset = 0; offset < all.size && is_equal;) {
        uint64_t end_offset = string_find_byte(all, 0, offset);
        if (end_offset == INVALID_OFFSET) break;
        String path = string_slice(all, offset, end_offset);
        offset = end_offset + 1;
        bool is_ignored_by_git = false;
        for (uint64_t ignored_offset = 0; ignored_offset < ignored.size && !is_ignored_by_git;) {
            uint64_t ignored_end_offset = string_find_byte(ignored, 0, ignored_offset);
            if (ignored_end_offset == INVALID_OFFSET) break;
            is_ignored_by_git = string_equals(string_slice(ignored, ignored_offset, ignored_end_offset), path);
            ignored_offset = ignored_end_offset + 1;
        }
        String shown_path = {};
        CHECK(git_path_precompose(project_repository(project_index), path, &git_arena, &shown_path));
        uint32_t entry_index = project_file_index_find(index, path);
        if (entry_index == INVALID_INDEX) entry_index = project_file_index_find(index, shown_path);
        // What lies below an ignored directory is not listed until the user opens the directory.
        if (entry_index == INVALID_INDEX) continue;
        checked_count += 1;
        if (index->entries[entry_index].is_ignored == is_ignored_by_git) continue;
        fprintf(stderr, "%.*s: git %s it, the Files tree %s\n", (int)path.size, (const char *)path.data,
                is_ignored_by_git ? "ignores" : "does not ignore",
                index->entries[entry_index].is_ignored ? "does" : "does not");
        is_equal = false;
    }
    arena_rewind(&git_arena, used_size);
    return is_equal && checked_count > 0;
}

static bool project_and_tree_are_expected(String directory) {
    uint32_t project_index = project_of(directory);
    oracle_settle(project_index);
    uint64_t used_size = git_arena.used_size;
    bool is_equal =
        oracle_changed_files_are_expected(project_index, directory, oracle_revision(directory, ORACLE_HEAD), ".");
    is_equal = files_tree_is_expected(directory) && is_equal;
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

// Rules at every level and of every form, and files for each to decide about.
static String repository_with_rules(const char *name) {
    String directory = repository_create(name, "");
    git(directory, "mkdir -p src/deep/deeper build out/keep docs logs 'with space' a/b/c/d vendor/lib tracked-dir");
    // Negations, anchors, "**", character classes, a trailing space that is escaped and one that is not,
    // an escaped "#" and "!", a directory rule and a file rule of one name.
    git(directory, "printf '%%s\\n' '# a comment' '*.o' '!keep.o' '/build/' 'out/*' '!out/keep/' 'logs' 'cache/' "
                   "'**/generated/**' 'a/**/d' '*.[ch]~' 'file[0-9].txt' '[!a-c]only.txt' 'trailing\\ ' 'stripped   ' "
                   "'\\#hash' '\\!bang' 'docs/*.pdf' 'te?t.txt' '*.tmp' > .gitignore");
    git(directory, "printf '%%s\\n' '!important.tmp' '/local-only' 'deep/*.log' > src/.gitignore");
    git(directory, "printf '%%s\\n' '*' '!*.keep' '!.gitignore' > src/deep/deeper/.gitignore");
    git(directory, "printf '%%s\\n' 'excluded-by-info' '*.private' > .git/info/exclude");
    git(directory,
        "echo tracked > tracked.o && echo tracked > tracked-dir/file.tmp && echo tracked > src/main.c && "
        "git add -f tracked.o tracked-dir/file.tmp src/main.c .gitignore src/.gitignore && git commit -q -m first");
    const char *const names[] = {
        "a.o",
        "keep.o",
        "src/b.o",
        "src/keep.o",
        "build/out.bin",
        "src/build/kept.txt",
        "out/drop.txt",
        "out/keep/kept.txt",
        "logs/x.log",
        "src/logs",
        "docs/a.pdf",
        "docs/a.txt",
        "src/generated/x/y.c",
        "a/b/c/d/file",
        "a/d/file",
        "main.c~",
        "file7.txt",
        "filex.txt",
        "donly.txt",
        "aonly.txt",
        "trailing ",
        "trailing",
        "stripped",
        "stripped   ",
        "#hash",
        "!bang",
        "test.txt",
        "teest.txt",
        "x.tmp",
        "src/important.tmp",
        "src/other.tmp",
        "src/local-only",
        "local-only",
        "src/deep/a.log",
        "src/deep/deeper/a.log",
        "src/deep/deeper/b.keep",
        "src/deep/deeper/c.txt",
        "excluded-by-info",
        "src/secret.private",
        "with space/file.txt",
        "vendor/lib/code.c",
        "global-ignored.txt",
        "src/global-ignored.txt",
        "default-ignored.txt",
        "tracked-dir/other.tmp",
        "cache",
        "src/cache/file",
        "normal.txt",
    };
    for (const char *file_name : names) {
        git(directory, "mkdir -p \"$(dirname '%s')\" && echo content > '%s'", file_name, file_name);
    }
    // Tracked files that match a rule and were changed, and one that was removed from disk.
    git(directory, "echo changed > tracked.o && echo changed > tracked-dir/file.tmp");
    return directory;
}

static void test_rules_of_every_level() {
    // The user's own excludes file, named by the user's configuration, which the git program reads
    // only when GIT_CONFIG_GLOBAL does not point elsewhere: HOME is the directory of this test.
    String directory = repository_with_rules("rules");
    unsetenv("GIT_CONFIG_GLOBAL");
    write_file(files.directory, "home/.gitconfig", "[core]\n\texcludesFile = ~/my-ignore\n");
    write_file(files.directory, "home/my-ignore", "global-ignored.txt\n");
    app_begin(900, 500, 2.0f, &directory, 1);
    CHECK(string_equals(git(directory, "git check-ignore global-ignored.txt"), string_literal("global-ignored.txt")));
    CHECK(project_and_tree_are_expected(directory));
    uint32_t project_index = project_of(directory);
    uint32_t count = project_git_changed_files(&app, project_index).count;
    save_frame("ignore-rules");

    // Rules change while the editor runs: a .gitignore is edited, one is removed, info/exclude is
    // written, and the user's file gets another rule.
    git(directory,
        "echo 'normal.txt' >> .gitignore && rm src/deep/deeper/.gitignore && echo 'aonly.txt' >> .git/info/exclude");
    write_file(files.directory, "home/my-ignore", "global-ignored.txt\nteest.txt\n");
    CHECK(project_and_tree_are_expected(directory));
    CHECK(project_git_changed_files(&app, project_index).count != count);
    app_end();

    // Without core.excludesFile the default file is $XDG_CONFIG_HOME/git/ignore.
    git(files.directory, "rm home/.gitconfig && mkdir -p home/xdg/git && echo 'default-ignored.txt' > home/xdg/git/ignore");
    app_begin(900, 500, 2.0f, &directory, 1);
    CHECK(string_equals(git(directory, "git check-ignore default-ignored.txt"), string_literal("default-ignored.txt")));
    CHECK(test_git_status(&git_arena, directory, "git check-ignore global-ignored.txt") != 0);
    CHECK(project_and_tree_are_expected(directory));
    app_end();
    git(files.directory, "rm home/xdg/git/ignore");
    setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
}

// A .gitignore that is itself untracked, ignored, a symbolic link, or absent with an index entry
// that is skipped in the work tree.
static void test_unusual_ignore_files() {
    String directory = repository_create("unusual", "");
    git(directory, "mkdir -p untracked-rules ignored-rules linked-rules skipped-rules present-skipped");
    git(directory, "echo '*.a' > untracked-rules/.gitignore && printf '.gitignore\\n*.b\\n' > ignored-rules/.gitignore");
    git(directory, "echo '*.c' > linked-rules/rules && ln -s rules linked-rules/.gitignore");
    git(directory,
        "echo '*.d' > skipped-rules/.gitignore && echo '*.e' > present-skipped/.gitignore && echo kept > kept.txt");
    git(directory, "git add kept.txt skipped-rules/.gitignore present-skipped/.gitignore && git commit -q -m first");
    git(directory, "git update-index --skip-worktree skipped-rules/.gitignore present-skipped/.gitignore && rm "
                   "skipped-rules/.gitignore");
    git(directory, "for d in untracked-rules ignored-rules linked-rules skipped-rules present-skipped; do "
                   "for e in a b c d e f; do echo content > $d/file.$e; done; done");
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    oracle_settle(project_index);
    // git reads the rules of the absent, skipped .gitignore from its index; the editor reads files
    // of the work tree only, and lists the one file those rules ignore.
    String revision = oracle_revision(directory, ORACLE_HEAD);
    oracle_expect_changes(directory, revision, ".");
    expect_change(string_literal("skipped-rules/file.d"), GitChangeKind::Untracked);
    CHECK(changed_files_are_expected(project_index));
    CHECK(string_equals(git(directory, "git check-ignore skipped-rules/file.d"), string_literal("skipped-rules/file.d")));
    app_end();
}

// A .gitignore beyond GIT_IGNORE_FILE_SIZE_LIMIT is not applied (GitIgnore.is_truncated): the
// status line says so once, and what its rules would ignore is shown, in the files of the project
// and among the changed files. More is shown than git shows, and nothing less.
static void test_rules_beyond_the_limit() {
    String directory = repository_create("cut-rules", "");
    write_file(directory, "kept.txt", "kept\n");
    commit_all(directory, "first");
    git(directory,
        "awk 'BEGIN { for (i = 0; i < 300000; i += 1) printf \"never-there-%%07d.txt\\n\", i; "
        "print \"*.cut\" }' > .gitignore && echo cut > a.cut && echo other > b.txt && "
        "test $(wc -c < .gitignore) -gt %llu",
        (unsigned long long)GIT_IGNORE_FILE_SIZE_LIMIT);
    CHECK(string_equals(git(directory, "git check-ignore a.cut"), string_literal("a.cut")));
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    String message = status_line_message(&app);
    CHECK(
        string_starts_with(message, string_literal("the ignore rules of ")) &&
        string_ends_with(message, string_literal(" are too many or too long: some ignored files are shown as not ignored")));
    oracle_settle(project_index);
    oracle_expect_changes(directory, oracle_revision(directory, ORACLE_HEAD), ".");
    expect_change(string_literal("a.cut"), GitChangeKind::Untracked);
    CHECK(changed_files_are_expected(project_index));
    const ProjectFileIndex *index = project_files_index(&app, project_index);
    uint32_t entry_index = project_file_index_find(index, string_literal("a.cut"));
    CHECK(index->is_ignore_truncated && entry_index != INVALID_INDEX && !index->entries[entry_index].is_ignored);
    save_frame("ignore-rules-cut");
    app_end();
}

int main() {
    project_git_tests_begin();
    test_rules_of_every_level();
    end_test("rules of every level");
    test_unusual_ignore_files();
    end_test("unusual ignore files");
    test_rules_beyond_the_limit();
    end_test("rules beyond the limit");
    project_git_tests_end();
    return test_finish("app_git_oracle_ignore");
}
