#include "test_app_project_git_fixture.h"

static String plain_repository;

static void repositories_create() {
    plain_repository = repository_create("plain", "");
    CHECK(mkdir(test_c_string(path_in(plain_repository, "source")), 0755) == 0);
    write_file(plain_repository, "source/one.txt", "one\ntwo\nthree\nfour\nfive\n");
    write_file(plain_repository, "top.txt", "top\n");
    commit_all(plain_repository, "first");
}

static void test_repository_open() {
    app_begin(800, 480, 2.0f, nullptr, 0);
    CHECK(used_repository_count() == 0);

    open_path(plain_repository);
    uint32_t top_index = project_of(plain_repository);
    const GitRepository *repository = project_repository(top_index);
    CHECK(repository != nullptr && string_equals(repository->work_tree_path, plain_repository));
    CHECK(repository != nullptr && repository->object_id_size == GIT_SHA1_SIZE);
    CHECK(message_is(""));

    // A project below the top of the work tree has the same repository, in values of its own.
    String source = path_in(plain_repository, "source");
    open_path(source);
    uint32_t source_index = project_of(source);
    repository = project_repository(source_index);
    CHECK(repository != nullptr && string_equals(repository->work_tree_path, plain_repository));
    CHECK(used_repository_count() == 2);
    CHECK(app.projects[source_index].git.repository_index != app.projects[top_index].git.repository_index);

    // A directory in no work tree: nothing is opened and nothing is said.
    String outside = test_path(&files, "outside");
    CHECK(mkdir(test_c_string(outside), 0755) == 0);
    open_path(outside);
    uint32_t outside_index = project_of(outside);
    CHECK(app.projects[outside_index].git.repository_state == ProjectGitRepositoryState::Absent);
    CHECK(used_repository_count() == 2 && message_is(""));

    CHECK(project_close(&app, source_index) && used_repository_count() == 1);
    CHECK(project_close(&app, top_index) && used_repository_count() == 0);
    CHECK(project_close(&app, outside_index));

    // Closed while the open job runs or waits: the entry is closed when the job is taken.
    for (uint32_t round = 0; round < 8; round += 1) {
        CHECK(app_open_path(&app, plain_repository));
        if (round % 2 == 1) app_run_frame(&app, nullptr, 0);
        CHECK(project_close(&app, project_of(plain_repository)));
        // The entry of the next round is another one while this one is still closing.
        CHECK(app_open_path(&app, plain_repository));
        app_run_frame(&app, nullptr, 0);
        CHECK(project_close(&app, project_of(plain_repository)));
        app_run_until_idle(&app);
        CHECK(used_repository_count() == 0 && app.jobs.started_count == 0);
    }
    app_end();
}

static void test_repository_unreadable() {
    String odd = repository_create("odd", "");
    write_file(odd, "a.txt", "a\n");
    commit_all(odd, "first");
    git(odd, "git config core.repositoryformatversion 1 && git config extensions.refStorage reftable");
    app_begin(800, 480, 2.0f, &odd, 1);
    uint32_t project_index = project_of(odd);
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(project_git->repository_state == ProjectGitRepositoryState::Unreadable && used_repository_count() == 0);
    // No message of this part: project_files reports the same repository, and the status line
    // holds one message. The item says that there is no diff, and why is said on request.
    CHECK(!string_starts_with(status_line_message(&app), string_literal("odd: ")));
    const StatusItem *item = status_item_starting_with("no diff: the repository is unreadable");
    CHECK(item != nullptr && item->color == ThemeColor::WarningText && item->command == Command::ChooseBase);
    CHECK(!status_has_item("main") && !status_has_item("base: HEAD"));
    CHECK(run("key Shift+Command+B") && app.focus == Focus::EditorArea && !app.git_tables.base_picker.is_open);
    CHECK(message_is("odd: no base to choose, the repository could not be read: it uses a format this editor does "
                     "not read (reftable refs)"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    // Frames that follow, and the window getting the focus, write nothing.
    status_line_set_message(&app, MessageKind::Information, string_literal(""));
    notice();
    CHECK(run("wait\nwait") && message_is("") && status_has_item("no diff: the repository is unreadable"));
    // The repository becomes one this editor reads: the item goes, the diff comes.
    git(odd, "git config --file .git/config --unset extensions.refStorage && "
             "git config --file .git/config core.repositoryformatversion 0");
    notice();
    CHECK(project_git->repository_state == ProjectGitRepositoryState::Open && project_git->open_problem_size == 0);
    CHECK(run("wait") && !status_has_item("no diff: the repository is unreadable") && status_has_item("base: HEAD"));
    app_end();
}

static void test_base_head() {
    app_begin(800, 480, 2.0f, &plain_repository, 1);
    uint32_t project_index = project_of(plain_repository);
    CHECK(base_commit_is(project_index, plain_repository, "HEAD") &&
          base_files_are(project_index, plain_repository, "HEAD"));
    CHECK(project_base(project_index) != nullptr && project_base(project_index)->file_count == 2);
    CHECK(used_base_count() == 1 && message_is(""));
    // Closed and opened again while the base is resolved: every entry is given back.
    for (uint32_t round = 0; round < 6; round += 1) {
        CHECK(project_close(&app, project_of(plain_repository)));
        CHECK(app_open_path(&app, plain_repository));
        for (uint32_t frame = 0; frame < round; frame += 1) app_run_frame(&app, nullptr, 0);
    }
    CHECK(project_close(&app, project_of(plain_repository)));
    app_run_until_idle(&app);
    CHECK(used_base_count() == 0 && used_repository_count() == 0);
    app_end();
}

// A HEAD without a commit has no base: the project is resolved, with no files.
static void test_base_without_commit() {
    String unborn = repository_create("unborn", "");
    write_file(unborn, "new.txt", "new\n");
    app_begin(800, 480, 2.0f, &unborn, 1);
    uint32_t project_index = project_of(unborn);
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(project_git->base_state == ProjectGitBaseState::Resolved && !project_git->has_base_commit);
    CHECK(project_git->is_head_unborn && project_base(project_index) != nullptr);
    CHECK(project_base(project_index) != nullptr && project_base(project_index)->file_count == 0);
    // Every line counts as added; the base item says why, and no message is written over what
    // another part may have to say about the project.
    CHECK(message_is("") && status_has_item("main") && status_has_item("base: HEAD (no commit yet)"));
    app_end();
}

static void test_tab_base_kinds() {
    String kinds = repository_create("kinds", "");
    write_file(kinds, "tracked.txt", "tracked\n");
    write_file(kinds, ".gitignore", "ignored/\n");
    write_file(kinds, "stand-in.bin",
               "version https://git-lfs.github.com/spec/v1\noid sha256:"
               "4d7a214614ab2935c943f9e0ff69d22eadbb8f32b1258daaa5e2ca24d17e2393\nsize 12345\n");
    git(kinds, "ln -s tracked.txt link.txt");
    commit_all(kinds, "first");
    CHECK(mkdir(test_c_string(path_in(kinds, "ignored")), 0755) == 0);
    write_file(kinds, "ignored/build.log", "one\ntwo\n");
    write_file(kinds, "untracked.txt", "new\n");
    git(kinds, "rm link.txt && echo regular > link.txt");
    // A nested clone and a file at or below a git directory belong to no base of this project.
    git(kinds, "git init -q -b main nested && echo inner > nested/inner.txt && git -C nested add -A && "
               "git -C nested commit -q -m inner");

    app_begin(800, 480, 2.0f, &kinds, 1);
    uint32_t project_index = project_of(kinds);

    uint32_t tab_index = open_file(kinds, "untracked.txt");
    CHECK(app.tabs[tab_index].git.base_kind == DiffBaseKind::Absent &&
          app.tabs[tab_index].diff.base_kind == DiffBaseKind::Absent);
    CHECK(app.tabs[tab_index].diff.hunks.count == 1 && app.tabs[tab_index].diff.hunks.items[0].document_line_count == 1);
    CHECK(project_git_tab_diff_base(&app, tab_index) == nullptr && message_is(""));

    tab_index = open_file(kinds, "ignored/build.log");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::Absent && app.tabs[tab_index].diff.hunks.count == 1);

    tab_index = open_file(kinds, "nested/inner.txt");
    CHECK(app.tabs[tab_index].git.base_kind == DiffBaseKind::None &&
          app.tabs[tab_index].diff.base_kind == DiffBaseKind::None);
    CHECK(app.tabs[tab_index].git.problem == ProjectGitProblem::OtherRepository && message_is(""));
    tab_index = open_file(kinds, ".git/HEAD");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None && message_is(""));
    CHECK(app.tabs[tab_index].git.problem == ProjectGitProblem::OutsideWorkTree);

    tab_index = open_file(kinds, "link.txt");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None);
    CHECK(app.tabs[tab_index].git.problem == ProjectGitProblem::SymbolicLink);
    CHECK(message_is("link.txt: no diff, it is a symbolic link at the base"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);

    tab_index = open_file(kinds, "stand-in.bin");
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None);
    CHECK(app.tabs[tab_index].git.problem == ProjectGitProblem::StoredInLfs);
    CHECK(message_is("stand-in.bin: no diff, the base version is stored in Git LFS"));
    // Said once: looking at the tab again does not repeat it.
    status_line_set_message(&app, MessageKind::Information, string_literal(""));
    CHECK(run("key Control+Tab\nwait\nkey Control+Shift+Tab\nwait") && message_is(""));

    CHECK(used_diff_base_count() == 0);
    CHECK(project_close(&app, project_index));
    app_run_until_idle(&app);
    CHECK(used_diff_base_count() == 0 && used_base_count() == 0 && used_repository_count() == 0);
    app_end();
}

// Edits in a tracked file: after each one the hunks turn the base into the document, and once the
// document is saved they are the hunks of the git program.
static void test_edit_tracked_file() {
    const char *path = "source/one.txt";
    app_begin(800, 480, 2.0f, &plain_repository, 1);
    uint32_t tab_index = open_file(plain_repository, path);
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab_matches_base(tab_index, plain_repository, "HEAD", path) && tab->diff.hunks.count == 0);
    CHECK(used_diff_base_count() == 1 && message_is(""));

    // A modified line.
    CHECK(run("key Down\ntext 2 \nwait"));
    CHECK(tab_matches_base(tab_index, plain_repository, "HEAD", path) && tab->diff.hunks.count == 1);
    CHECK(run("key Command+S\nwait") && tab_hunks_equal_git_diff(tab_index, plain_repository, "HEAD", path));
    // Added lines.
    CHECK(run("key Command+Down\ntext six\nkey Return\ntext seven\nkey Return\nwait"));
    CHECK(tab_matches_base(tab_index, plain_repository, "HEAD", path) && tab->diff.hunks.count == 2);
    CHECK(run("key Command+S\nwait") && tab_hunks_equal_git_diff(tab_index, plain_repository, "HEAD", path));
    // Removed lines.
    CHECK(run("key Command+Up\nkey Down\nkey Down\nkey Shift+Down\nkey Shift+Down\nkey Backspace\nwait"));
    CHECK(tab_matches_base(tab_index, plain_repository, "HEAD", path) && tab->diff.hunks.count == 2);
    CHECK(run("key Command+S\nwait") && tab_hunks_equal_git_diff(tab_index, plain_repository, "HEAD", path));
    CHECK(string_equals(test_file_bytes(&files, path_in(plain_repository, path)),
                        string_literal("one\n2 two\nfive\nsix\nseven\n")));

    // Every frame on the way has hunks that describe the document: follow keeps them so.
    CHECK(run("key Command+Up\ntext zero\nkey Return"));
    CHECK(tab_matches_base(tab_index, plain_repository, "HEAD", path));
    CHECK(run("key Command+Down\ntext eight"));
    CHECK(tab_matches_base(tab_index, plain_repository, "HEAD", path));

    // Everything undone: no hunks.
    for (uint32_t step = 0; step < 16; step += 1) CHECK(run("key Command+Z"));
    CHECK(run("wait") && tab->diff.hunks.count == 0 && tab_matches_base(tab_index, plain_repository, "HEAD", path));
    CHECK(run("key Command+S\nwait") && tab_hunks_equal_git_diff(tab_index, plain_repository, "HEAD", path));
    CHECK(string_equals(test_file_bytes(&files, path_in(plain_repository, path)),
                        base_file_bytes(plain_repository, "HEAD", path)));

    CHECK(tab_close(&app, tab_index));
    app_run_until_idle(&app);
    CHECK(used_diff_base_count() == 0);
    app_end();
}

// A project that is a directory below the top of the work tree: paths are looked up from the top.
static void test_project_below_top() {
    String source = path_in(plain_repository, "source");
    app_begin(800, 480, 2.0f, &source, 1);
    uint32_t project_index = project_of(source);
    CHECK(base_files_are(project_index, plain_repository, "HEAD"));
    uint32_t tab_index = open_file(plain_repository, "source/one.txt");
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab->project_index == project_index && tab->diff.hunks.count == 0);
    CHECK(run("key Command+Down\ntext below\nkey Return\nkey Command+S\nwait") && tab->diff.hunks.count == 1);
    CHECK(tab_matches_base(tab_index, plain_repository, "HEAD", "source/one.txt"));
    CHECK(tab_hunks_equal_git_diff(tab_index, plain_repository, "HEAD", "source/one.txt"));
    git(plain_repository, "git checkout -q -- source/one.txt");
    app_end();
}

// A file in a submodule belongs to the submodule's work tree: no diff in the project around it,
// and a diff in a project that is the submodule.
static void test_submodule() {
    String super = repository_create("super", "");
    write_file(super, "own.txt", "own\n");
    git(super, "git -c protocol.file.allow=always submodule --quiet add '%s' sub", test_c_string(plain_repository));
    commit_all(super, "with a submodule");
    app_begin(800, 480, 2.0f, &super, 1);
    uint32_t super_index = project_of(super);
    uint32_t outer_tab_index = open_file(super, "sub/top.txt");
    CHECK(app.tabs[outer_tab_index].project_index == super_index);
    CHECK(app.tabs[outer_tab_index].diff.base_kind == DiffBaseKind::None && message_is(""));
    CHECK(app.tabs[outer_tab_index].git.problem == ProjectGitProblem::OtherRepository);
    uint32_t own_tab_index = open_file(super, "own.txt");
    CHECK(app.tabs[own_tab_index].diff.base_kind == DiffBaseKind::Present);

    String sub = path_in(super, "sub");
    open_path(sub);
    uint32_t sub_index = project_of(sub);
    const GitRepository *repository = project_repository(sub_index);
    CHECK(repository != nullptr && string_equals(repository->work_tree_path, sub));
    CHECK(repository != nullptr && string_equals(repository->git_directory_path, path_in(super, ".git/modules/sub")));
    uint32_t inner_tab_index = open_file(super, "sub/top.txt");
    const Tab *inner_tab = &app.tabs[inner_tab_index];
    CHECK(inner_tab->project_index == sub_index && inner_tab->document_index == app.tabs[outer_tab_index].document_index);
    CHECK(inner_tab->diff.base_kind == DiffBaseKind::Present && inner_tab->diff.hunks.count == 0);
    CHECK(run("text typed \nwait") && inner_tab->diff.hunks.count == 1);
    CHECK(tab_matches_base(inner_tab_index, sub, "HEAD", "top.txt"));
    CHECK(app.tabs[outer_tab_index].diff.base_kind == DiffBaseKind::None && message_is(""));
    app_end();
}

static void test_sha256() {
    String directory = repository_create("sha256", "--object-format=sha256");
    write_file(directory, "long.txt", "one\ntwo\nthree\n");
    commit_all(directory, "first");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const GitRepository *repository = project_repository(project_index);
    CHECK(repository != nullptr && repository->object_id_size == GIT_SHA256_SIZE);
    CHECK(base_commit_is(project_index, directory, "HEAD") && base_files_are(project_index, directory, "HEAD"));
    uint32_t tab_index = open_file(directory, "long.txt");
    const Tab *tab = &app.tabs[tab_index];
    CHECK(run("key Down\nkey Shift+Down\nkey Backspace\nkey Command+S\nwait") && tab->diff.hunks.count == 1);
    CHECK(tab_matches_base(tab_index, directory, "HEAD", "long.txt"));
    CHECK(tab_hunks_equal_git_diff(tab_index, directory, "HEAD", "long.txt"));
    commit_all(directory, "second");
    notice();
    CHECK(base_commit_is(project_index, directory, "HEAD") && tab->diff.hunks.count == 0);
    app_end();
}

// Both sides of a diff are decoded alike: "\r\n" stays in the lines, UTF-16 becomes UTF-8.
static void test_encodings() {
    String directory = repository_create("encodings", "");
    write_file(directory, "crlf.txt", "one\r\ntwo\r\nthree\r\n");
    git(directory,
        "{ printf '\\377\\376'; printf 'eins\\nzw\\303\\266lf\\ndrei\\n' | iconv -f UTF-8 -t UTF-16LE; } > wide.txt");
    write_file(directory, "marked.txt", "\xEF\xBB\xBFone\ntwo\n");
    commit_all(directory, "first");
    app_begin(800, 480, 2.0f, &directory, 1);

    uint32_t tab_index = open_file(directory, "crlf.txt");
    const Tab *tab = &app.tabs[tab_index];
    CHECK(app.documents[tab->document_index].line_terminator == LineTerminator::CarriageReturnLineFeed);
    CHECK(tab->diff.hunks.count == 0 && tab_matches_base(tab_index, directory, "HEAD", "crlf.txt"));
    CHECK(run("key Down\nkey Command+Right\nkey Return\ntext inserted\nkey Command+S\nwait") && tab->diff.hunks.count == 1);
    CHECK(tab->diff.hunks.items[0].base_line_count == 0 && tab->diff.hunks.items[0].document_line_count == 1);
    CHECK(tab_matches_base(tab_index, directory, "HEAD", "crlf.txt"));
    CHECK(tab_hunks_equal_git_diff(tab_index, directory, "HEAD", "crlf.txt"));

    tab_index = open_file(directory, "wide.txt");
    tab = &app.tabs[tab_index];
    CHECK(app.documents[tab->document_index].encoding == FileEncoding::Utf16LittleEndian);
    String wide_text = string_literal("eins\nzw\xC3\xB6lf\ndrei\n");
    CHECK(tab->diff.hunks.count == 0 && tab_hunks_are_exact(tab_index, wide_text));
    CHECK(run("key Down\nkey Shift+Down\nkey Backspace\ntext vier\nkey Return\nwait") && tab->diff.hunks.count == 1);
    CHECK(tab_hunks_are_exact(tab_index, wide_text));
    CHECK(tab->diff.hunks.items[0].base_first_line == 1 && tab->diff.hunks.items[0].base_line_count == 1);
    CHECK(run("key Command+Z\nkey Command+Z\nkey Command+Z\nwait") && tab->diff.hunks.count == 0);

    tab_index = open_file(directory, "marked.txt");
    tab = &app.tabs[tab_index];
    CHECK(app.documents[tab->document_index].has_byte_order_mark);
    CHECK(tab->diff.hunks.count == 0 && tab_hunks_are_exact(tab_index, string_literal("one\ntwo\n")));
    CHECK(message_starts_with("saved "));
    app_end();
}

// A frame of the application with a diff: modified, added and removed lines, in both themes and
// at both scales, for the eye (CX_FRAME_DIRECTORY).
static void test_frames() {
    String pictures = repository_create("pictures", "");
    write_file(pictures, "shapes.cpp",
               "#include \"shapes.h\"\n\n// The area of a rectangle.\nint area(int width, int height) {\n"
               "    return width * height;\n}\n\nint perimeter(int width, int height) {\n"
               "    int sum = width + height;\n    return 2 * sum;\n}\n\n// Unused since the last release.\n"
               "int diagonal_squared(int width, int height) {\n    return width * width + height * height;\n}\n\n"
               "int main() {\n    return area(3, 4) + perimeter(3, 4);\n}\n");
    commit_all(pictures, "first");
    write_file(pictures, "shapes.cpp",
               "#include \"shapes.h\"\n\n// The area of a rectangle.\nlong area(long width, long height) {\n"
               "    return width * height;\n}\n\nint perimeter(int width, int height) {\n"
               "    return 2 * (width + height);\n}\n\n"
               "// The volume of a box.\nlong volume(long width, long height, long depth) {\n"
               "    return area(width, height) * depth;\n}\n\n"
               "int main() {\n    return (int)area(3, 4) + perimeter(3, 4);\n}\n");
    for (uint32_t variant = 0; variant < 4; variant += 1) {
        uint32_t scale = variant % 2 + 1;
        app_begin(560 * scale, 380 * scale, (float)scale, &pictures, 1);
        app.is_side_panel_visible = false;
        if (variant >= 2) CHECK(theme_set_built_in(&app.theme, string_literal("light")));
        uint32_t tab_index = open_file(pictures, "shapes.cpp");
        CHECK(tab_matches_base(tab_index, pictures, "HEAD", "shapes.cpp") && app.tabs[tab_index].diff.hunks.count == 4);
        CHECK(tab_hunks_equal_git_diff(tab_index, pictures, "HEAD", "shapes.cpp"));
        const char *names[] = {"project_git_diff_dark_1x", "project_git_diff_dark_2x", "project_git_diff_light_1x",
                               "project_git_diff_light_2x"};
        save_frame(names[variant]);
        CHECK(!app.draw_list.is_truncated);
        app_end();
    }
}

int main() {
    project_git_tests_begin();
    repositories_create();

    test_repository_open();
    end_test("repository_open");
    test_repository_unreadable();
    end_test("repository_unreadable");

    test_base_head();
    end_test("base_head");
    test_base_without_commit();
    end_test("base_without_commit");

    test_tab_base_kinds();
    end_test("tab_base_kinds");

    test_edit_tracked_file();
    end_test("edit_tracked_file");

    test_project_below_top();
    end_test("project_below_top");
    test_submodule();
    end_test("submodule");
    test_sha256();
    end_test("sha256");
    test_encodings();
    end_test("encodings");
    test_frames();
    end_test("frames");

    project_git_tests_end();
    return test_finish("app_project_git");
}
