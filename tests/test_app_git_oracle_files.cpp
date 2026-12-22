#include "test_app_git_oracle.h"

// Shapes of files: line terminators that git converts, filters, kinds of entries that change,
// names the volume takes for the same, and sizes.

static String repository_with_file(const char *name, const char *configuration) {
    String directory = repository_create(name, "");
    if (configuration[0] != 0) git(directory, "%s", configuration);
    return directory;
}

// Writes `line_count` numbered lines, each ended by `terminator`; the lines of `changed_step` say so.
static void write_terminated_lines(String directory, const char *name, uint32_t line_count, const char *terminator,
                                   uint32_t changed_step) {
    StringBuilder text = string_builder_create(64 * (uint64_t)line_count + 64, &git_arena);
    for (uint32_t line = 0; line < line_count; line += 1) {
        char buffer[64];
        snprintf(buffer, sizeof(buffer), "line %u%s%s", line,
                 changed_step != 0 && line % changed_step == 0 ? " changed" : "", terminator);
        string_builder_append(&text, string_from_c_string(buffer));
    }
    CHECK(test_file_write(path_in(directory, name), string_builder_string(&text)));
}

static bool file_is_expected(String directory, const char *path, uint64_t hunk_count) {
    uint64_t used_size = git_arena.used_size;
    String revision = oracle_revision(directory, ORACLE_HEAD);
    OracleHunks hunks_result = OracleHunks::Different;
    uint32_t tab_index = oracle_check_file(directory, revision, path, &hunks_result);
    bool is_equal = tab_index != INVALID_INDEX && hunks_result == OracleHunks::Equal;
    if (is_equal && app.tabs[tab_index].diff.hunks.count != hunk_count) {
        fprintf(stderr, "%s: %llu hunks, %llu were expected\n", path,
                (unsigned long long)app.tabs[tab_index].diff.hunks.count, (unsigned long long)hunk_count);
        is_equal = false;
    }
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

static bool changes_are_expected(String directory) {
    uint32_t project_index = project_of(directory);
    uint64_t used_size = git_arena.used_size;
    oracle_settle(project_index);
    bool is_equal =
        oracle_changed_files_are_expected(project_index, directory, oracle_revision(directory, ORACLE_HEAD), ".");
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

// The blob has "\n" and the work tree "\r\n", because the user's git converts on checkout: git
// reports no change, and neither does the editor; a line the user changes is one changed line.
static void test_converted_line_terminators() {
    const char *const configurations[] = {
        "git config core.autocrlf true",
        "git config core.eol crlf && echo '* text=auto' > .gitattributes",
        "echo '*.txt text eol=crlf' > .gitattributes",
    };
    for (uint32_t kind = 0; kind < 3; kind += 1) {
        char name[32];
        snprintf(name, sizeof(name), "terminators-%u", kind);
        String directory = repository_with_file(name, configurations[kind]);
        write_terminated_lines(directory, "converted.txt", 30, "\n", 0);
        write_terminated_lines(directory, "edited.txt", 30, "\n", 0);
        commit_all(directory, "first");
        // What a checkout writes under this configuration.
        git(directory, "rm converted.txt edited.txt && git checkout -q -- . && grep -q $'\\r' converted.txt");
        CHECK(string_equals(git(directory, "git cat-file blob HEAD:converted.txt | grep -c $'\\r' || true"),
                            string_literal("0")));
        write_terminated_lines(directory, "edited.txt", 30, "\r\n", 7);
        app_begin(900, 500, 2.0f, &directory, 1);
        CHECK(changes_are_expected(directory));
        CHECK(file_is_expected(directory, "converted.txt", 0));
        CHECK(file_is_expected(directory, "edited.txt", 5));
        if (kind == 0) save_frame("autocrlf");
        // Typing into the converted file and saving it keeps its line terminators and changes one line.
        open_file(directory, "converted.txt");
        CHECK(run("text typed \nkey Command+S\nwait"));
        CHECK(changes_are_expected(directory) && file_is_expected(directory, "converted.txt", 1));
        CHECK(string_equals(git(directory, "grep -c $'\\r$' converted.txt"), string_literal("30")));
        app_end();
    }
}

// True when the tab of the file holds its base, has `hunk_count` hunks, and outside them the two
// texts are equal line by line without their line terminators.
static bool tab_has_hunks(String directory, const char *path, uint64_t hunk_count) {
    uint32_t tab_index = open_file(directory, path);
    const Tab *tab = &app.tabs[tab_index];
    const DiffBase *diff_base = project_git_tab_diff_base(&app, tab_index);
    if (diff_base == nullptr || !tab->diff.has_hunks || tab->diff.hunks.count != hunk_count) return false;
    uint64_t used_size = git_arena.used_size;
    String base_text = oracle_without_carriage_returns(document_bytes(&diff_base->document, &git_arena));
    String document_text =
        oracle_without_carriage_returns(document_bytes(&app.documents[tab->document_index].document, &git_arena));
    bool is_exact = hunks_turn_into(tab->diff.hunks.items, tab->diff.hunks.count, base_text, document_text);
    arena_rewind(&git_arena, used_size);
    return is_exact;
}

// Without a conversion in git's configuration the line terminators are content for git: a file
// whose terminators all changed is modified in every line. The editor compares lines without
// their terminators: its tab shows the lines whose text changed and no others, and its list
// holds the file only when "\r\n" was taken out of it, not when it was put in (rule 4 of
// git/git_changed_files.h).
static void test_unconverted_line_terminators() {
    String directory = repository_with_file("unconverted", "printf '*.bin binary\\n*.raw -text\\n' > .gitattributes");
    write_terminated_lines(directory, "to-crlf.txt", 20, "\n", 0);
    write_terminated_lines(directory, "to-lf.txt", 20, "\r\n", 0);
    write_terminated_lines(directory, "mixed.txt", 20, "\n", 0);
    write_terminated_lines(directory, "kept.raw", 20, "\r\n", 0);
    write_terminated_lines(directory, "data.bin", 20, "\r\n", 0);
    commit_all(directory, "first");
    write_terminated_lines(directory, "to-crlf.txt", 20, "\r\n", 0);
    write_terminated_lines(directory, "to-lf.txt", 20, "\n", 0);
    git(directory, "printf 'line 0\\nline 1\\r\\nline 2\\nline 3 changed\\r\\n' > mixed.txt");
    write_terminated_lines(directory, "kept.raw", 20, "\r\n", 5);
    write_terminated_lines(directory, "data.bin", 20, "\n", 0);
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    oracle_settle(project_index);
    CHECK(string_equals(git(directory, "git diff --name-only HEAD | tr '\\n' ' '"),
                        string_literal("data.bin kept.raw mixed.txt to-crlf.txt to-lf.txt ")));
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    const char *const listed[] = {"data.bin", "kept.raw", "mixed.txt", "to-lf.txt"};
    CHECK(shown.count == 4);
    for (uint32_t index = 0; index < 4 && shown.count == 4; index += 1) {
        CHECK(string_equals(shown.items[index].path, string_from_c_string(listed[index])));
    }
    CHECK(tab_has_hunks(directory, "to-crlf.txt", 0) && tab_has_hunks(directory, "to-lf.txt", 0));
    CHECK(tab_has_hunks(directory, "data.bin", 0) && tab_has_hunks(directory, "mixed.txt", 1));
    CHECK(file_is_expected(directory, "kept.raw", 4));
    CHECK(status_has_item("CRLF"));
    save_frame("terminators-changed");
    app_end();
}

// Filters that make the blob something else than the file: the stand-in of Git LFS, another
// encoding in the work tree, an expanded $Id$.
static void test_filters() {
    String directory =
        repository_with_file("filters", "printf '*.dat filter=lfs diff=lfs merge=lfs -text\\n"
                                        "*.utf16 text working-tree-encoding=UTF-16LE-BOM\\n*.id ident\\n' > .gitattributes");
    write_file(directory, "clean.sh",
               "#!/bin/sh\ncat >/dev/null\nprintf 'version https://git-lfs.github.com/spec/v1\\n"
               "oid sha256:4d7a214614ab2935c943f9e0ff69d22eadbb8f32b1258daaa5e2ca24d17e2393\\nsize 12345\\n'\n");
    git(directory, "chmod +x clean.sh && git config filter.lfs.clean \"$PWD/clean.sh\" && git config filter.lfs.smudge cat");
    write_file(directory, "large.dat", "what the user sees in the work tree\nline two\n");
    git(directory, "printf '\\377\\376o\\000n\\000e\\000\\n\\000t\\000w\\000o\\000\\n\\000' > text.utf16");
    write_file(directory, "version.id", "first\n$Id$\nlast\n");
    commit_all(directory, "first");
    CHECK(string_starts_with(git(directory, "git cat-file blob HEAD:large.dat"), string_literal("version https://git-lfs")));
    CHECK(string_equals(git(directory, "git cat-file blob HEAD:text.utf16"), string_literal("one\ntwo")));
    git(directory, "rm version.id && git checkout -q -- version.id && grep -q 'Id: ' version.id");

    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(changes_are_expected(directory) && project_git_changed_files(&app, project_index).count == 0);
    // The stand-in is no base to compare with, which the tab says.
    uint32_t tab_index = open_file(directory, "large.dat");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None &&
          app.tabs[tab_index].git.problem == ProjectGitProblem::StoredInLfs);
    CHECK(message_is("large.dat: no diff, the base version is stored in Git LFS"));
    // The work tree holds UTF-16, the blob UTF-8: both are decoded, and nothing differs.
    CHECK(file_is_expected(directory, "text.utf16", 0));
    CHECK(run("text typed \nkey Command+S\nwait"));
    CHECK(file_is_expected(directory, "text.utf16", 1) && changes_are_expected(directory));
    CHECK(string_equals(git(directory, "git diff --name-only HEAD"), string_literal("text.utf16")));
    // An expanded $Id$ is a changed line for the editor, which applies no filter; git reports none.
    tab_index = open_file(directory, "version.id");
    CHECK(tab_matches_base(tab_index, directory, "HEAD", "version.id") && app.tabs[tab_index].diff.hunks.count == 1);
    CHECK(git(directory, "git diff HEAD -- version.id").size == 0);
    // Once such a file was written again without another content, git still reports nothing; the
    // list calls it modified, because it applies no filter.
    git(directory, "sleep 1 && touch large.dat version.id");
    oracle_settle(project_index);
    CHECK(git(directory, "git diff --name-only HEAD -- large.dat version.id").size == 0);
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    CHECK(shown.count == 3 && string_equals(shown.items[0].path, string_literal("large.dat")));
    save_frame("filters");
    app_end();
}

// An entry that became another kind of entry, and a mode that changed alone.
static void test_kinds_and_modes() {
    String directory = repository_with_file("kinds", "git config core.fileMode true");
    git(directory, "mkdir -p was-directory/deep && echo inside > was-directory/deep/file.txt && echo file > was-file && "
                   "echo target > target.txt && ln -s target.txt was-link && echo script > script.sh && "
                   "echo other > other.sh && chmod +x other.sh && : > empty.txt && echo filled > emptied.txt && "
                   "printf 'binary\\000content\\001\\n\\377\\376\\n' > binary.bin");
    commit_all(directory, "first");
    git(directory, "rm -rf was-directory && echo now a file > was-directory && rm was-file && mkdir was-file && "
                   "echo now inside > was-file/inside.txt && rm was-link && echo now a file > was-link && "
                   "chmod +x script.sh && chmod -x other.sh && echo filled > empty.txt && : > emptied.txt && "
                   "printf 'binary\\000changed\\001\\n\\377\\376\\nmore\\n' > binary.bin");
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    // git lists the two files whose mode alone changed; the list holds what differs in content.
    oracle_settle(project_index);
    String revision = oracle_revision(directory, ORACLE_HEAD);
    oracle_expect_changes(directory, revision, ".");
    uint32_t kept_count = 0;
    uint32_t mode_count = 0;
    for (uint32_t index = 0; index < expected_change_count; index += 1) {
        if (string_ends_with(expected_changes[index].path, string_literal(".sh"))) {
            mode_count += 1;
            continue;
        }
        expected_changes[kept_count] = expected_changes[index];
        kept_count += 1;
    }
    expected_change_count = kept_count;
    CHECK(mode_count == 2 && changed_files_are_expected(project_index));
    CHECK(file_is_expected(directory, "script.sh", 0));
    CHECK(file_is_expected(directory, "empty.txt", 1) && file_is_expected(directory, "emptied.txt", 1));
    CHECK(file_is_expected(directory, "binary.bin", 2));
    // A directory at the base has no text; a symbolic link at the base is not compared.
    uint32_t tab_index = open_file(directory, "was-directory");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Absent);
    tab_index = open_file(directory, "was-link");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None &&
          app.tabs[tab_index].git.problem == ProjectGitProblem::SymbolicLink);
    tab_index = open_file(directory, "was-file/inside.txt");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Absent);
    // With core.fileMode off git does not look at the mode either.
    git(directory, "git config core.fileMode false");
    CHECK(changes_are_expected(directory));
    app_end();
}

// core.symlinks is false, as git sets it on a volume without symbolic links: a link is checked
// out as a file that holds the path it leads to, and git compares that file with the link.
static void test_symbolic_links_as_files() {
    String directory = repository_with_file("links-as-files", "");
    git(directory, "echo target > target.txt && ln -s target.txt link && ln -s target.txt changed-link && "
                   "ln -s target.txt removed-link && mkdir sub && ln -s ../target.txt sub/link");
    commit_all(directory, "links");
    git(directory, "git config core.symlinks false && rm link changed-link removed-link sub/link && "
                   "git checkout -q -- link changed-link sub/link && test -f link && ! test -L link && "
                   "printf other.txt > changed-link && printf target.txt > untracked-link");
    app_begin(900, 500, 2.0f, &directory, 1);
    CHECK(changes_are_expected(directory));
    // A link made by hand in such a work tree is a file to git, which never reads where it leads.
    git(directory, "rm link && ln -s changed-link link");
    CHECK(changes_are_expected(directory));
    app_end();
}

// Names that this volume takes for the same file: another case, another Unicode normalization.
static void test_names_the_volume_folds() {
    String directory =
        repository_with_file("folded", "git config core.ignorecase true && git config core.precomposeunicode true");
    // "ü" precomposed in the index and decomposed on disk; "Readme.txt" renamed to "README.TXT".
    git(directory, "mkdir -p Source && echo one > Readme.txt && echo one > Source/Main.c");
    git(directory, "printf 'one\\n' > \"$(printf 'f\\303\\274r.txt')\" && git add -A && git commit -q -m first");
    git(directory, "mv Readme.txt readme.tmp && mv readme.tmp README.TXT && mv Source source.tmp && mv source.tmp SOURCE");
    git(directory, "rm \"$(printf 'f\\303\\274r.txt')\" && printf 'one\\ntwo\\n' > \"$(printf 'fu\\314\\210r.txt')\"");
    git(directory, "echo two >> README.TXT && echo two >> SOURCE/Main.c");
    app_begin(900, 500, 2.0f, &directory, 1);
    CHECK(changes_are_expected(directory));
    CHECK(project_git_changed_files(&app, project_of(directory)).count == 3);
    // Opened under the name the disk has, each finds the base under the name git has.
    String revision = oracle_revision(directory, ORACLE_HEAD);
    const char *const disk_names[] = {"README.TXT", "SOURCE/Main.c", "fu\xcc\x88r.txt"};
    const char *const git_names[] = {"Readme.txt", "Source/Main.c", "f\xc3\xbcr.txt"};
    for (uint32_t index = 0; index < 3; index += 1) {
        uint32_t tab_index = open_file(directory, disk_names[index]);
        CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Present && app.tabs[tab_index].diff.hunks.count == 1);
        CHECK(tab_matches_base(tab_index, directory, "HEAD", git_names[index]));
    }
    CHECK(revision.size > 0);
    // The Files tree asks with the names the disk has.
    uint32_t project_index = project_of(directory);
    for (uint32_t index = 0; index < 3; index += 1) {
        CHECK(project_git_path_state(&app, project_index, string_from_c_string(disk_names[index]), &git_arena) ==
              ProjectGitPathState::Modified);
    }
    CHECK(project_git_path_state(&app, project_index, string_literal("SOURCE"), &git_arena) ==
          ProjectGitPathState::HoldsChanges);
    CHECK(project_git_path_state(&app, project_index, string_literal("source/other.c"), &git_arena) ==
          ProjectGitPathState::Unchanged);
    save_frame("folded-names");
    app_end();
}

// A blob larger than the editor holds as a base: on request, it takes a gigabyte of disk.
static void test_large_base() {
    if (getenv("CX_SOAK") == nullptr) return;
    String directory = repository_with_file("large", "git config core.bigFileThreshold 1g");
    git(directory, "awk 'BEGIN { for (i = 0; i < 9000000; i += 1) printf \"line %%d of a file that is too large as a "
                   "base\\n\", i }' > large.txt");
    git(directory, "echo small > small.txt && git add -A && git commit -q -m first && echo more >> large.txt && echo more "
                   ">> small.txt");
    app_begin(900, 500, 2.0f, &directory, 1);
    CHECK(changes_are_expected(directory));
    uint32_t tab_index = open_file(directory, "large.txt");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None &&
          app.tabs[tab_index].git.problem == ProjectGitProblem::TooLarge);
    printf("  a base of %s bytes: %.*s\n", (const char *)git(directory, "git cat-file -s HEAD:large.txt").data,
           (int)status_line_message(&app).size, (const char *)status_line_message(&app).data);
    CHECK(file_is_expected(directory, "small.txt", 1));
    app_end();
}

int main() {
    project_git_tests_begin();
    test_converted_line_terminators();
    end_test("converted line terminators");
    test_unconverted_line_terminators();
    end_test("unconverted line terminators");
    test_filters();
    end_test("filters");
    test_kinds_and_modes();
    end_test("kinds and modes");
    test_symbolic_links_as_files();
    end_test("symbolic links as files");
    test_names_the_volume_folds();
    end_test("names the volume folds");
    test_large_base();
    end_test("large base");
    project_git_tests_end();
    return test_finish("app_git_oracle_files");
}
