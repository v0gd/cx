#include "git/git_ignore.h"
#include "platform/platform_test.h"
#include "test_app_project_files_model.h"

// The ignore rules where they end: a git directory spelled in another case, rules that reach a
// limit, a repository that cannot be opened, a file that git tracks. And what a build never does:
// write.

static Arena model_arena;
static Arena scratch_arena;
static Arena tree_arena;

static ProjectFileBuildResult index_build(ProjectFileIndex *index, String root, const ProjectFileIndex *previous,
                                          const char *changed_directory) {
    static uint64_t generation = 0;
    generation += 1;
    ProjectFileChange change = {};
    ProjectFileIndexRequest request = {};
    request.project_path = root;
    request.previous = previous;
    if (changed_directory != nullptr) {
        change.directory = string_from_c_string(changed_directory);
        request.changes = &change;
        request.change_count = 1;
    }
    request.limits = project_file_limits_default();
    request.limits.build_nanoseconds_limit = UINT64_MAX;
    request.generation = generation;
    uint64_t used_size = scratch_arena.used_size;
    ProjectFileBuildResult result = project_file_index_create(index, &request, &scratch_arena, nullptr);
    CHECK(scratch_arena.used_size == used_size);
    return result;
}

static bool index_equals_tree(const ProjectFileIndex *index, String root) {
    uint64_t used_size = model_arena.used_size;
    String list_path = path_join(files.user_directory, string_literal("asked-paths"), &model_arena);
    FileModel model = file_model_create(root, nullptr, 0, list_path, &model_arena);
    bool is_equal = file_model_equals_index(&model, index);
    arena_rewind(&model_arena, used_size);
    return is_equal;
}

static bool is_ignored(const ProjectFileIndex *index, const char *path) {
    uint32_t entry_index = project_file_index_find(index, string_from_c_string(path));
    CHECK(entry_index != INVALID_INDEX);
    return entry_index != INVALID_INDEX && index->entries[entry_index].is_ignored;
}

static PlatformEvent change_event(uint32_t project_index, const char *directory) {
    PlatformEvent event = {};
    event.kind = PlatformEventKind::DirectoryChange;
    event.watch_id = app.projects[project_index].watch_id;
    event.text = string_from_c_string(directory);
    return event;
}

static void stop_watch(uint32_t project_index) {
    platform_unwatch_directory(app.projects[project_index].watch_id);
    PlatformEvent events[64];
    uint32_t event_count = platform_wait_events(events, 64, 0.0);
    app_run_frame(&app, events, event_count);
    app_run_until_idle(&app);
}

// On a volume that ignores case in names, the directory the git program uses may be spelled
// ".GIT": it is no more part of the tree than ".git".
static void test_git_directory_in_another_case() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("spelled"), arena);
    test_git_run(arena, files.directory,
                 "mkdir -p spelled/sub/inner && cd spelled && git init -q . && printf '*.o\\n' > .gitignore && "
                 "touch a.o a.c sub/b.o && git init -q sub/inner && touch sub/inner/c.o");
    if (pathconf(string_to_c_string(root, arena), _PC_CASE_SENSITIVE) != 0) {
        printf(
            "the volume of the test directory tells names apart by case: a git directory in another case is not tested\n");
        arena_rewind(arena, 0);
        return;
    }
    test_git_run(arena, root,
                 "mv .git .git-moving && mv .git-moving .GIT && mv sub/inner/.git sub/inner/.g && "
                 "mv sub/inner/.g sub/inner/.Git && printf '*.c\\n' > sub/inner/.Git/info/exclude && "
                 "touch sub/inner/d.c");
    ProjectFileIndex index = {};
    CHECK(index_build(&index, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index.has_ignore_rules && index_equals_tree(&index, root));
    CHECK(project_file_index_find(&index, string_literal(".GIT")) == INVALID_INDEX);
    CHECK(project_file_index_find(&index, string_literal("sub/inner/.Git")) == INVALID_INDEX);
    CHECK(is_ignored(&index, "a.o") && !is_ignored(&index, "a.c") && is_ignored(&index, "sub/b.o"));
    CHECK(!is_ignored(&index, "sub/inner/c.o") && is_ignored(&index, "sub/inner/d.c"));
    CHECK(index.entry_count == 9);

    // What git does inside it shows nowhere, and a change of its info/exclude reaches the rules.
    ProjectFileIndex next = {};
    CHECK(index_build(&next, root, &index, ".GIT/objects/ab") == ProjectFileBuildResult::Unchanged);
    test_git_run(arena, root, "printf 'a.c\\n' > .GIT/info/exclude && printf '*.o\\n' > sub/inner/.Git/info/exclude");
    CHECK(index_build(&next, root, &index, "sub/inner/.Git/info") == ProjectFileBuildResult::Built);
    CHECK(is_ignored(&next, "a.c") && is_ignored(&next, "sub/inner/c.o") && !is_ignored(&next, "sub/inner/d.c"));
    CHECK(index_equals_tree(&next, root));
    project_file_index_destroy(&next);
    project_file_index_destroy(&index);
    arena_rewind(arena, 0);
}

// Rules that reach a limit of git/git_ignore.h: the index says so, also when most of it was
// taken over from the index before, and stops saying so when the rules are in bounds again.
static void test_truncated_rules() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("cut"), arena);
    test_git_run(arena, files.directory,
                 "mkdir -p cut/long/below cut/other && cd cut && git init -q . && "
                 "touch long/a.o long/below/b.o other/c.o && printf '*.o\\n' > .gitignore");
    StringBuilder pattern = string_builder_create(GIT_IGNORE_PATTERN_SIZE_LIMIT + 16, arena);
    for (uint32_t index = 0; index < GIT_IGNORE_PATTERN_SIZE_LIMIT + 1; index += 1)
        string_builder_append_byte(&pattern, 'x');
    string_builder_append_byte(&pattern, '\n');
    String long_rules = path_join(root, string_literal("long/.gitignore"), arena);
    CHECK(test_file_write(long_rules, string_builder_string(&pattern)));

    ProjectFileIndex index = {};
    CHECK(index_build(&index, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index.is_ignore_truncated && index.is_complete && !index.is_truncated && is_ignored(&index, "long/a.o"));
    CHECK(test_file_write(path_join(root, string_literal("other/new"), arena), {}));
    ProjectFileIndex next = {};
    CHECK(index_build(&next, root, &index, "other") == ProjectFileBuildResult::Built);
    CHECK(next.is_ignore_truncated && project_file_index_find(&next, string_literal("other/new")) != INVALID_INDEX);
    project_file_index_destroy(&index);
    // Nothing changed: the index stays, and still says so.
    CHECK(index_build(&index, root, &next, "other") == ProjectFileBuildResult::Unchanged);
    CHECK(test_file_write(long_rules, string_literal("a.*\n")));
    CHECK(index_build(&index, root, &next, "long") == ProjectFileBuildResult::Built);
    CHECK(!index.is_ignore_truncated && index_equals_tree(&index, root));
    project_file_index_destroy(&next);
    project_file_index_destroy(&index);

    // The application says it once.
    CHECK(test_file_write(long_rules, string_builder_string(&pattern)));
    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    stop_watch(project_index);
    CHECK(project_files_index(&app, project_index)->is_ignore_truncated);
    CHECK(message_starts_with("the ignore rules of ") &&
          string_find_byte(status_line_message(&app), '/', 0) == INVALID_OFFSET &&
          string_ends_with(status_line_message(&app),
                           string_literal(" are too many or too long: some ignored files are shown as not ignored")));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    status_line_dismiss_problem(&app);
    status_line_set_message(&app, MessageKind::Information, string_literal("something else"));
    CHECK(test_file_write(path_join(root, string_literal("other/newer"), arena), {}));
    PlatformEvent event = change_event(project_index, "other");
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
    const ProjectFileIndex *in_use = project_files_index(&app, project_index);
    CHECK(in_use->is_ignore_truncated && project_file_index_find(in_use, string_literal("other/newer")) != INVALID_INDEX);
    CHECK(message_is("something else"));
    app_end();
    arena_rewind(arena, 0);
}

// A work tree whose repository cannot be opened: nothing is ignored, the index says why, and the
// status line says it once. When the repository can be opened again its rules apply.
static void test_unreadable_repository() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("format"), arena);
    test_git_run(arena, files.directory,
                 "mkdir -p format/sub && cd format && git init -q . && touch a.o sub/b.o a.c && "
                 "printf '*.o\\n' > .gitignore && git config core.repositoryformatversion 99");
    ProjectFileIndex index = {};
    CHECK(index_build(&index, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index.is_repository_unreadable && !index.has_ignore_rules && index.is_complete && index.entry_count == 6);
    CHECK(!is_ignored(&index, "a.o") && !is_ignored(&index, "sub/b.o"));
    ProjectFileIndex next = {};
    CHECK(index_build(&next, root, &index, ".git") == ProjectFileBuildResult::Unchanged);
    project_file_index_destroy(&index);

    app_begin(800, 480, 2.0f, &root, 1);
    uint32_t project_index = app.active_project_index;
    stop_watch(project_index);
    CHECK(project_files_index(&app, project_index)->is_repository_unreadable);
    // The project is named as the messages of its git state name it, not by its whole path.
    CHECK(message_is("the ignore rules of format are not applied: its git repository cannot be read"));
    CHECK(app.status_line.message_kind == MessageKind::Warning);
    status_line_dismiss_problem(&app);
    status_line_set_message(&app, MessageKind::Information, string_literal("something else"));
    PlatformEvent event = change_event(project_index, "sub");
    CHECK(test_file_write(path_join(root, string_literal("sub/new"), arena), {}));
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
    CHECK(project_file_index_find(project_files_index(&app, project_index), string_literal("sub/new")) != INVALID_INDEX);
    CHECK(message_is("something else"));

    test_git_run(arena, root, "sed -i '' 's/repositoryformatversion = 99/repositoryformatversion = 0/' .git/config");
    event = change_event(project_index, ".git");
    app_run_frame(&app, &event, 1);
    app_run_until_idle(&app);
    const ProjectFileIndex *in_use = project_files_index(&app, project_index);
    CHECK(!in_use->is_repository_unreadable && in_use->has_ignore_rules && is_ignored(in_use, "a.o"));
    CHECK(index_equals_tree(in_use, root));
    app_end();
    arena_rewind(arena, 0);
}

// What is ignored is decided by the rules alone: the git index is not read, so a file that
// matches a rule counts as ignored although git tracks it.
static void test_tracked_file() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("tracked"), arena);
    test_git_run(arena, files.directory,
                 "mkdir tracked && cd tracked && git init -q . && printf '*.log\\n' > .gitignore && "
                 "touch kept.log other.log && git add -f kept.log");
    ProjectFileIndex index = {};
    CHECK(index_build(&index, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    CHECK(is_ignored(&index, "kept.log") && is_ignored(&index, "other.log") && index_equals_tree(&index, root));
    project_file_index_destroy(&index);
    arena_rewind(arena, 0);
}

// A build reads: afterwards every file and directory of the project, of its git directories and
// of what its symbolic links point to has the size, the times and the permissions it had.
static void test_nothing_is_written() {
    Arena *arena = &tree_arena;
    String root = path_join(files.directory, string_literal("untouched/project"), arena);
    test_git_run(
        arena, files.directory,
        "mkdir -p untouched/outside/below untouched/project/src/inner untouched/project/out && cd untouched/project && "
        "git init -q . && git init -q src/inner && printf 'out/\\n' > .gitignore && printf '*.o\\n' > .git/info/exclude && "
        "touch src/a.c src/b.o src/inner/c out/d ../outside/e ../outside/below/f && "
        "ln -s ../outside 'link to outside' && ln -s ../../outside/below src/link");
    const char *list = "find . ../outside -exec stat -f '%N %m %c %z %Sp' {} + | sort";
    String before = test_git_run(arena, root, "%s", list);
    CHECK(before.size > 1000);
    ProjectFileIndex index = {};
    CHECK(index_build(&index, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    CHECK(index_equals_tree(&index, root) && index.has_ignore_rules && !index.entries[0].is_unreadable);
    uint32_t link = project_file_index_find(&index, string_literal("link to outside"));
    CHECK(link != INVALID_INDEX && index.entries[link].kind == ProjectFileKind::SymbolicLink &&
          index.entries[link].end_index == link + 1);
    CHECK(project_file_index_find(&index, string_literal("src/link/f")) == INVALID_INDEX);
    ProjectFileIndex again = {};
    CHECK(index_build(&again, root, &index, "src") == ProjectFileBuildResult::Unchanged);
    CHECK(index_build(&again, root, &index, ".git/info") == ProjectFileBuildResult::Unchanged);
    String requested = string_literal("out");
    ProjectFileIndexRequest request = {};
    request.project_path = root;
    request.previous = &index;
    request.requested_directories = &requested;
    request.requested_directory_count = 1;
    request.limits = project_file_limits_default();
    request.limits.build_nanoseconds_limit = UINT64_MAX;
    request.generation = 1ull << 32;
    CHECK(project_file_index_create(&again, &request, &scratch_arena, nullptr) == ProjectFileBuildResult::Built);
    CHECK(project_file_index_find(&again, string_literal("out/d")) != INVALID_INDEX);
    String after = test_git_run(arena, root, "%s", list);
    CHECK(string_equals(before, after));
    project_file_index_destroy(&again);
    // And where nothing can be written, a build finds the same.
    test_git_run(arena, files.directory, "chmod -R a-w untouched");
    CHECK(index_build(&again, root, nullptr, nullptr) == ProjectFileBuildResult::Built);
    CHECK(file_index_equals_index(&again, &index));
    project_file_index_destroy(&again);
    project_file_index_destroy(&index);
    test_git_run(arena, files.directory, "chmod -R u+w untouched");
    arena_rewind(arena, 0);
}

int main() {
    app_tests_begin();
    test_git_environment_set(files.user_directory);
    model_arena = arena_create(256ull << 20);
    scratch_arena = arena_create(16ull << 20);
    tree_arena = arena_create(16ull << 20);
    test_git_directory_in_another_case();
    test_truncated_rules();
    test_unreadable_repository();
    test_tracked_file();
    test_nothing_is_written();
    arena_destroy(&tree_arena);
    arena_destroy(&scratch_arena);
    arena_destroy(&model_arena);
    test_files_end(&files);
    return test_finish("app_project_files_rules");
}
