#include "test_app_project_git_fixture.h"

// Whatever keeps the tab that is shown from having a diff is said by an item of the status line,
// in every frame: no tab with a file is without a diff and without words for it.

static void draw() {
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
}

static uint32_t reason_count() {
    uint32_t count = 0;
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        const StatusItem *item = &app.status_line.items[index];
        if (string_starts_with({item->text, item->text_size}, string_literal("no diff: "))) count += 1;
    }
    return count;
}

// True when the status line says `reason`, and nothing else, about there being no diff.
static bool reason_is(const char *reason, ThemeColor color) {
    draw();
    const StatusItem *item = status_item_starting_with("no diff: ");
    bool is_said = item != nullptr && reason_count() == 1 &&
                   string_equals({item->text, item->text_size}, string_from_c_string(reason)) && item->color == color;
    if (!is_said) {
        fprintf(stderr, "the status line does not say \"%s\":", reason);
        for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
            fprintf(stderr, " [%.*s]", (int)app.status_line.items[index].text_size,
                    (const char *)app.status_line.items[index].text);
        }
        fprintf(stderr, "\n");
    }
    return is_said && status_item_starting_with("+") == nullptr && status_item_starting_with("comparing") == nullptr;
}

// True when the status line shows the lines that differ and gives no reason against a diff.
static bool counts_are_shown(const char *first_part) {
    draw();
    bool is_shown = reason_count() == 0 && status_has_item(first_part) && status_item_starting_with("comparing") == nullptr;
    if (!is_shown) {
        fprintf(stderr, "the status line does not show %s:", first_part);
        for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
            fprintf(stderr, " [%.*s]", (int)app.status_line.items[index].text_size,
                    (const char *)app.status_line.items[index].text);
        }
        fprintf(stderr, "\n");
    }
    return is_shown;
}

static String object_path(String directory, const char *revision) {
    String id = git(directory, "git rev-parse '%s'", revision);
    char name[128];
    snprintf(name, sizeof(name), ".git/objects/%.2s/%.*s", (const char *)id.data, (int)id.size - 2,
             (const char *)id.data + 2);
    return path_in(directory, name);
}

static void test_no_repository() {
    String plain = test_path(&files, "plain");
    CHECK(mkdir(test_c_string(plain), 0755) == 0);
    write_file(plain, "notes.txt", "notes\n");
    app_begin(1800, 400, 1.0f, &plain, 1);
    CHECK(reason_is("no diff: no repository", ThemeColor::TextDim));
    open_file(plain, "notes.txt");
    CHECK(reason_is("no diff: no repository", ThemeColor::TextDim) && message_is(""));
    // A repository is made: the words go.
    git(plain, "git init -q -b main . && git add -A && git commit -q -m first");
    notice();
    CHECK(counts_are_shown("+0") && status_has_item("main"));
    app_end();
    end_test("no_repository");
}

static void test_files_of_no_base() {
    String directory = repository_create("places", "");
    write_file(directory, "tracked.txt", "tracked\n");
    write_file(directory, ".gitignore", "ignored/\n");
    commit_all(directory, "first");
    CHECK(mkdir(test_c_string(path_in(directory, "ignored")), 0755) == 0);
    write_file(directory, "ignored/build.log", "one\ntwo\n");
    git(directory, "git init -q -b main nested && echo inner > nested/inner.txt && git -C nested add -A && "
                   "git -C nested commit -q -m inner");
    String other = repository_create("other", "");
    write_file(other, "top.txt", "top\n");
    commit_all(other, "first");
    git(directory, "git -c protocol.file.allow=always submodule --quiet add '%s' sub", test_c_string(other));
    commit_all(directory, "with a submodule");
    write_file(directory, "untracked.txt", "one\n");
    write_file(files.directory, "outside.txt", "outside\n");

    app_begin(1800, 400, 1.0f, &directory, 1);
    open_file(directory, "tracked.txt");
    CHECK(counts_are_shown("+0") && !status_has_item("not at the base"));

    // Not at the base: every line is added, and the words say why.
    open_file(directory, "untracked.txt");
    CHECK(counts_are_shown("+1") && status_has_item("not at the base"));
    save_frame("project_git_not_at_the_base");
    open_file(directory, "ignored/build.log");
    CHECK(counts_are_shown("+2") && status_has_item("not at the base"));

    // Files that belong to no base of the project: said by the item alone, they are nothing to warn about.
    open_file(directory, "nested/inner.txt");
    CHECK(reason_is("no diff: in another repository", ThemeColor::TextDim) && message_is(""));
    CHECK(app.tabs[app_active_tab(&app)].git.problem == ProjectGitProblem::OtherRepository);
    save_frame("project_git_in_another_repository");
    open_file(directory, "sub/top.txt");
    CHECK(reason_is("no diff: in another repository", ThemeColor::TextDim) && message_is(""));
    open_file(directory, ".git/HEAD");
    CHECK(reason_is("no diff: outside the work tree", ThemeColor::TextDim) && message_is(""));
    CHECK(app.tabs[app_active_tab(&app)].git.problem == ProjectGitProblem::OutsideWorkTree);
    // Typing changes nothing about it, and neither does another look at HEAD.
    CHECK(run("text typed\nwait") && reason_is("no diff: outside the work tree", ThemeColor::TextDim));
    CHECK(run("key Command+Z\nwait"));
    notice();
    CHECK(reason_is("no diff: outside the work tree", ThemeColor::TextDim) && message_is(""));

    // A document without a file has nothing to be compared with.
    CHECK(run("key Command+N\nwait"));
    draw();
    CHECK(reason_count() == 0 && status_item_starting_with("+") == nullptr && !status_has_item("not at the base"));

    // A file outside the project is shown in a project of its own, which has no repository here.
    open_file(files.directory, "outside.txt");
    CHECK(app.active_project_index != project_of(directory));
    CHECK(reason_is("no diff: no repository", ThemeColor::TextDim) && message_is(""));
    app_end();
    end_test("files_of_no_base");
}

static void test_versions_that_cannot_be_compared() {
    String directory = repository_create("versions", "");
    write_file(directory, "damaged.txt", "damaged\n");
    write_file(directory, "missing.txt", "missing\n");
    write_file(directory, "stand-in.bin",
               "version https://git-lfs.github.com/spec/v1\noid sha256:"
               "4d7a214614ab2935c943f9e0ff69d22eadbb8f32b1258daaa5e2ca24d17e2393\nsize 12345\n");
    git(directory, "ln -s damaged.txt link.txt");
    String other = repository_create("inner", "");
    write_file(other, "top.txt", "top\n");
    commit_all(other, "first");
    git(directory, "git -c protocol.file.allow=always submodule --quiet add '%s' sub", test_c_string(other));
    commit_all(directory, "first");
    git(directory, "rm link.txt && echo regular > link.txt");
    git(directory, "git submodule --quiet deinit -f sub && rm -rf sub && echo regular > sub");
    String damaged_path = object_path(directory, "HEAD:damaged.txt");
    git(directory, "chmod u+w '%s' && echo garbage > '%s'", test_c_string(damaged_path), test_c_string(damaged_path));
    git(directory, "rm -f '%s'", test_c_string(object_path(directory, "HEAD:missing.txt")));

    app_begin(1800, 400, 1.0f, &directory, 1);
    open_file(directory, "link.txt");
    CHECK(reason_is("no diff: symbolic link at the base", ThemeColor::WarningText));
    CHECK(message_is("link.txt: no diff, it is a symbolic link at the base"));
    open_file(directory, "sub");
    CHECK(reason_is("no diff: submodule at the base", ThemeColor::WarningText));
    CHECK(message_is("sub: no diff, it is a submodule at the base"));
    open_file(directory, "stand-in.bin");
    CHECK(reason_is("no diff: stored in Git LFS", ThemeColor::WarningText));
    open_file(directory, "damaged.txt");
    CHECK(reason_is("no diff: the base is unreadable", ThemeColor::WarningText));
    CHECK(message_is("damaged.txt: no diff, the base could not be read: it is damaged"));
    open_file(directory, "missing.txt");
    CHECK(reason_is("no diff: an object is missing", ThemeColor::WarningText));
    CHECK(message_is("missing.txt: no diff, an object of the base is missing from the repository"));
    save_frame("project_git_no_diff_warning");
    // The reason stays while the document is edited.
    CHECK(run("text typed\nwait") && reason_is("no diff: an object is missing", ThemeColor::WarningText));
    app_end();
    end_test("versions_that_cannot_be_compared");
}

int main() {
    project_git_tests_begin();
    test_no_repository();
    test_files_of_no_base();
    test_versions_that_cannot_be_compared();
    project_git_tests_end();
    return test_finish("app_project_git_reasons");
}
