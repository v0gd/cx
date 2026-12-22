#include <sys/stat.h>

#include "git/git_file.h"
#include "test_app_side_panel_changes.h"

// The side panel and repositories as the git program makes them: ten thousand changed files
// against what git lists, the order of the two trees against each other, and what the changes
// tree says of a repository that is being looked for, has no commit yet, or lost its base.

static void make_empty_project(const char *name) {
    project_directory = test_path(&files, name);
    CHECK(mkdir(test_c_string(project_directory), 0755) == 0);
    String resolved = {};
    CHECK(file_path_resolve(project_directory, &files.arena, &resolved) == FileResult::Ok);
    project_directory = resolved;
}

static void begin_project(uint32_t width, uint32_t height, float scale_factor) {
    app_begin(width, height, scale_factor, &project_directory, 1);
    CHECK(app.active_project_index != INVALID_INDEX);
    model_reset();
    model_change_count = 0;
}

static void refresh() {
    uint32_t project_index = app.active_project_index;
    project_files_rebuild(&app, project_index);
    project_git_request_check(&app, project_index);
    project_git_request_changed_files(&app, project_index);
    app_run_until_idle(&app);
    CHECK(!project_git_changed_files(&app, project_index).is_listing);
    model_read_changes();
}

constexpr uint32_t LARGE_DIRECTORY_COUNT = 40;
constexpr uint32_t LARGE_FILE_COUNT = 250;

// The name of a directory of the large repository: capital letters in some, and pairs of which
// one name begins with the other and goes on with a byte that stands in front of "/".
static String large_directory_name(uint8_t *bytes, uint32_t directory) {
    switch (directory % 4) {
    case 0: return numbered_name(bytes, "Dir", directory, 2, "");
    case 1: return numbered_name(bytes, "dir", directory, 2, "");
    case 2: return numbered_name(bytes, "lib", directory, 2, "-old");
    default: return numbered_name(bytes, "lib", directory - 1, 2, "");
    }
}

// The paths of the rows of files of a tree, in the order of the rows, one behind the other with
// a newline behind each.
static String file_row_paths(SidePanelTreeKind kind, Arena *arena, uint32_t *file_count) {
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, kind, &row_count);
    StringBuilder text = string_builder_create(1 << 20, arena);
    uint8_t bytes[GIT_PATH_SIZE_LIMIT];
    *file_count = 0;
    for (uint32_t row_index = 0; row_index < row_count; row_index += 1) {
        if (rows[row_index].is_directory || rows[row_index].kind != SidePanelRowKind::Item) continue;
        uint64_t size = 0;
        CHECK(side_panel_row_path(&app, app.active_project_index, kind, row_index, bytes, sizeof(bytes), &size));
        string_builder_append(&text, {bytes, size});
        string_builder_append_byte(&text, '\n');
        *file_count += 1;
    }
    CHECK(!text.is_truncated);
    return string_builder_string(&text);
}

// Ten thousand files of a repository, every one changed: the changes tree has what git lists,
// and its files stand in the order in which the files tree has them.
static void test_many_changed_files_of_a_repository() {
    make_empty_project("large");
    run_in_project("git init -q -b main . && for d in $(seq 0 39); do "
                   "case $((d % 4)) in 0) n=$(printf Dir%02d $d);; 1) n=$(printf dir%02d $d);; "
                   "2) n=$(printf lib%02d-old $d);; 3) n=$(printf lib%02d $((d - 1)));; esac; mkdir $n; "
                   "for f in $(seq 1 250); do case $((f % 3)) in 0) echo x > $n/File_$f.txt;; 1) echo x > $n/file_$f.txt;; "
                   "2) echo x > $n/FILE$f;; esac; done; done && echo x > README && echo x > a.txt && echo x > B.txt && "
                   "git add -A && git commit -q -m one");
    run_in_project("find . -type f -not -path './.git/*' -exec sh -c 'for f; do echo y >> \"$f\"; done' sh {} + && "
                   "for n in Dir00 dir01 lib02 lib02-old; do echo n > $n/new_file; echo n > $n/New_file2; done && "
                   "echo n > Makefile && echo n > makefile.old");
    begin_project(1400, 1200, 1.0f);
    uint8_t name[32];
    for (uint32_t directory = 0; directory < LARGE_DIRECTORY_COUNT; directory += 1) {
        String path = large_directory_name(name, directory);
        CHECK(side_panel_path_set_insert(&files_tree()->toggled, path));
        model_expand(path);
    }
    refresh();
    constexpr uint32_t CHANGE_COUNT = LARGE_DIRECTORY_COUNT * LARGE_FILE_COUNT + 3 + 8 + 2;
    CHECK(model_change_count == CHANGE_COUNT);
    uint64_t used_size = files.arena.used_size;
    uint32_t files_count = 0;
    String files_paths = file_row_paths(SidePanelTreeKind::Files, &files.arena, &files_count);

    uint64_t step_count = panel()->derive_step_count;
    PlatformEvent show_changes = key_event(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    FrameTimes times = run_until_rows_are_current(&show_changes);
    uint64_t steps = panel()->derive_step_count - step_count;
    model_reset();
    model_read_changes();
    CHECK(changes_equal_model() && button_has_label(changes_button_rectangle(), "Changes 10013"));
    uint32_t changes_count = 0;
    String changes_paths = file_row_paths(SidePanelTreeKind::Changes, &files.arena, &changes_count);
    CHECK(files_count == CHANGE_COUNT && changes_count == CHANGE_COUNT && string_equals(files_paths, changes_paths));
    // The directory whose name another one begins with stands in front of it, and capital
    // letters do not part the names: not the order of the list, which the model above shares.
    uint32_t row_count = 0;
    const SidePanelRow *rows = side_panel_rows(&app, app.active_project_index, SidePanelTreeKind::Changes, &row_count);
    CHECK(row_count == CHANGE_COUNT + LARGE_DIRECTORY_COUNT && rows[0].is_directory && rows[0].path_size == 5);
    CHECK(string_starts_with(changes_paths, string_literal("Dir00/FILE101\nDir00/FILE104\n")));
    CHECK(string_find(changes_paths, string_literal("\nDir00/file_100.txt\nDir00/File_102.txt\nDir00/file_103.txt\n"), 0) !=
          INVALID_OFFSET);
    CHECK(string_find(changes_paths, string_literal("\nlib02/new_file\nlib02/New_file2\nlib02-old/FILE101\n"), 0) !=
          INVALID_OFFSET);
    CHECK(string_ends_with(changes_paths, string_literal("\na.txt\nB.txt\nMakefile\nmakefile.old\nREADME\n")));
    arena_rewind(&files.arena, used_size);
    CHECK(steps == 1);
    printf("%u changed files of a repository in %u directories: rows after %llu steps, %.2f ms in all\n", CHANGE_COUNT,
           LARGE_DIRECTORY_COUNT, (unsigned long long)steps, times.total_milliseconds);

    // Files removed, a directory removed, a commit: the tree follows git.
    run_in_project("rm -r Dir04 && rm dir01/FILE2 lib02/file_1.txt && git add dir05 && git commit -q -m two");
    refresh();
    CHECK(model_change_count == CHANGE_COUNT - LARGE_FILE_COUNT && changes_equal_model());
    press_key(Key::End, 0);
    CHECK(drawn_changes_equal_model());
    app_end();
}

static bool has_tab_of(const char *name) {
    const Project *project = &app.projects[app.active_project_index];
    for (uint32_t index = 0; index < project->tab_count; index += 1) {
        const AppDocument *document = &app.documents[app.tabs[project->tab_indices[index]].document_index];
        if (string_ends_with({document->path, document->path_size}, string_from_c_string(name))) return true;
    }
    return false;
}

// What the changes tree says in place of rows, each time of a repository that is in that state.
static void test_repository_states() {
    // A directory that lies in no work tree.
    make_empty_project("no-repository");
    make_file("plain.txt", "plain\n");
    begin_project(1200, 700, 1.0f);
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    CHECK(app.projects[app.active_project_index].git.repository_state == ProjectGitRepositoryState::Absent);
    CHECK(list_says("no repository") && base_button_rectangle().height == 0.0f && panel_row_count() == 0);
    CHECK(button_has_label(changes_button_rectangle(), "Changes"));
    // The keys find nothing to move to, and a press on the empty list gives the panel the focus.
    press_key(Key::Down, 0);
    press_key(Key::Return, 0);
    press_key(Key::End, 0);
    press_key(Key::PageDown, 0);
    press_key(Key::Right, 0);
    CHECK(changes_tree()->selected_row == INVALID_INDEX && app.focus == Focus::SidePanel);
    CHECK(app.projects[app.active_project_index].tab_count == 0);
    // A repository that is made there is found when the project is next looked at.
    run_in_project("git init -q -b main . && git add -A && git commit -q -m one && echo more >> plain.txt");
    refresh();
    CHECK(changes_equal_model() && panel_row_count() == 1 && button_has_label(base_button_rectangle(), "base: HEAD"));
    app_end();

    // The first frame of a project: the job that opens the repository has only been started.
    app_forget_last_run();
    PlatformOptions platform_options = {};
    platform_options.is_headless = true;
    platform_options.headless_width = 1200;
    platform_options.headless_height = 700;
    platform_options.headless_scale_factor = 1.0f;
    CHECK(platform_create(&platform_options));
    AppOptions options = {};
    options.is_headless = true;
    options.headless_width = 1200;
    options.headless_height = 700;
    options.headless_scale_factor = 1.0f;
    options.paths[0] = project_directory;
    options.path_count = 1;
    app_create(&app, &options);
    PlatformEvent show_changes = key_event(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    app_run_frame(&app, &show_changes, 1);
    CHECK(app.projects[app.active_project_index].git.repository_state == ProjectGitRepositoryState::Opening);
    CHECK(list_says("looking for a repository") && base_button_rectangle().height == 0.0f);
    CHECK(button_has_label(changes_button_rectangle(), "Changes") && panel_row_count() == 0);
    save_frame("side_panel_changes_looking");
    app_run_until_idle(&app);
    model_reset();
    model_read_changes();
    CHECK(changes_equal_model() && panel_row_count() == 1);
    app_end();

    // A repository without a commit: HEAD names a branch that is not there yet, and every file
    // is one that git does not know.
    make_empty_project("no-commit");
    make_file("first.txt", "first\n");
    run_in_project("git init -q -b main .");
    begin_project(1200, 700, 1.0f);
    press_key(Key::K, MODIFIER_SHIFT | MODIFIER_COMMAND);
    refresh();
    const ProjectGit *git = &app.projects[app.active_project_index].git;
    CHECK(git->repository_state == ProjectGitRepositoryState::Open && changes_equal_model() && panel_row_count() == 1);
    CHECK(button_has_label(base_button_rectangle(), "base: HEAD (no commit yet)"));
    run_in_project("git add -A && git commit -q -m one && echo second > second.txt");
    refresh();
    CHECK(git->base_state == ProjectGitBaseState::Resolved && changes_equal_model() && panel_row_count() == 1);

    // The base is a tag, and the tag is removed.
    run_in_project("git tag v1");
    static ProjectGitBaseChoice choice;
    choice = {};
    choice.kind = ProjectGitBaseKind::RefTip;
    choice.ref_kind = GitRefKind::Tag;
    memcpy(choice.ref_name, "v1", 2);
    choice.ref_name_size = 2;
    CHECK(project_git_set_base_choice(&app, app.active_project_index, &choice));
    refresh();
    CHECK(git->base_state == ProjectGitBaseState::Resolved && changes_equal_model() && panel_row_count() == 1);
    CHECK(button_has_label(base_button_rectangle(), "base: v1"));
    run_in_project("git tag -d v1 >/dev/null");
    uint32_t project_index = app.active_project_index;
    project_git_request_check(&app, project_index);
    app_run_until_idle(&app);
    CHECK(git->base_state == ProjectGitBaseState::Failed);
    CHECK(list_says("no base to compare with") && base_button_rectangle().height > 0.0f && panel_row_count() == 0);
    save_frame("side_panel_changes_no_base");
    // The button is there to choose another one.
    Rectangle button = base_button_rectangle();
    send_pointer(PlatformEventKind::PointerPress, button.x + button.width / 2.0f, button.y + button.height / 2.0f);
    send_pointer(PlatformEventKind::PointerRelease, button.x + button.width / 2.0f, button.y + button.height / 2.0f);
    app_run_until_idle(&app);
    CHECK(app.focus == Focus::BasePicker);
    press_key(Key::Escape, 0);
    CHECK(!has_tab_of("first.txt"));
    app_end();
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    test_many_changed_files_of_a_repository();
    test_repository_states();
    test_files_end(&files);
    return test_finish("app_side_panel_repository");
}
