#include "test_app_git_oracle.h"

// Damage to the files of a git directory that the editor reads, through the application: HEAD, the
// ref of the branch, packed-refs, the configuration, the git index, a loose commit, tree and blob,
// a pack and its pack index file; each cut off, with flipped or overwritten bytes, empty, enormous,
// a directory, and a symbolic link to itself. Whatever a file holds, the editor goes on as an
// editor; what it shows of the repository is what the whole repository holds or what the git
// program says of the damaged one; what it cannot show it says; and when the file is whole again
// everything is shown again without anything the user does.

constexpr uint32_t DAMAGE_TARGET_LIMIT = 16;
constexpr uint32_t DAMAGE_FILE_COUNT = 2;
constexpr uint32_t DAMAGE_CHANGE_LIMIT = 32;
// Larger than every size the reader accepts: GIT_INDEX_FILE_SIZE_LIMIT, GIT_PACKED_REFS_SIZE_LIMIT.
constexpr uint64_t DAMAGE_ENORMOUS_SIZE = 3ull << 30;

static const char *const DAMAGE_FILES[DAMAGE_FILE_COUNT] = {"changes.txt", "kept.txt"};

struct DamageTarget {
    const char *name;
    String path;
    String content;
    mode_t mode;
};

enum struct DamageShape : uint8_t {
    Empty,
    Enormous,       // its content, and zeros up to DAMAGE_ENORMOUS_SIZE that take no room on disk
    Directory,
    LinkToItself,
    Random,         // test_damage_apply
};

// What the whole repository shows.
struct DamageTruth {
    GitObjectId base_commit_id;
    String base_texts[DAMAGE_FILE_COUNT];
    ExpectedChange changes[DAMAGE_CHANGE_LIMIT];
    uint32_t change_count;
};

// The files in the order damage_repository_create adds them.
constexpr uint32_t TARGET_BRANCH_REF = 1;
constexpr uint32_t TARGET_PACKED_REFS = 2;
constexpr uint32_t TARGET_PACK = 8;
constexpr uint32_t TARGET_PACK_INDEX_FILE = 9;

static DamageTarget targets[DAMAGE_TARGET_LIMIT];
static uint32_t target_count;
static DamageTruth truth;
static OracleBase truth_base;
static uint64_t slowest_look_nanoseconds;
static uint32_t whole_count;
static uint32_t confirmed_count;
static uint32_t told_count;

static void add_target(String directory, const char *name, String relative_path) {
    ASSERT(target_count < DAMAGE_TARGET_LIMIT);
    DamageTarget *target = &targets[target_count];
    target->name = name;
    target->path = path_join(directory, relative_path, &git_arena);
    struct stat status;
    CHECK(lstat(test_c_string(target->path), &status) == 0 && S_ISREG(status.st_mode));
    target->mode = status.st_mode & 0777;
    test_file_read(target->path, &git_arena, &target->content);
    CHECK(target->content.data != nullptr);
    target_count += 1;
}

static void add_object_target(String directory, const char *name, const char *revision) {
    String digits = git(directory, "git rev-parse '%s'", revision);
    char path[256];
    snprintf(path, sizeof(path), ".git/objects/%.2s/%.*s", (const char *)digits.data, (int)digits.size - 2,
             (const char *)digits.data + 2);
    add_target(directory, name, string_copy(string_from_c_string(path), &git_arena));
}

// Two commits in a pack with packed refs, a third in loose objects with the ref of its branch in a
// file, and the changes of change_work_tree on top.
static String damage_repository_create() {
    String directory = repository_create("damage", "");
    commit_first(directory);
    git(directory, "git branch old && git tag -a v1 -m 'version one'");
    write_file(directory, "kept.txt", "kept\nsecond\n");
    commit_all(directory, "second");
    git(directory, "git gc -q --prune=now && test -f .git/packed-refs && test ! -f .git/refs/heads/main");
    write_numbered_lines(directory, "changes.txt", 40, 11, " third");
    commit_all(directory, "third");
    change_work_tree(directory, " changed");
    git(directory, "git status >/dev/null");
    target_count = 0;
    add_target(directory, "HEAD", string_literal(".git/HEAD"));
    add_target(directory, "the ref of the branch", string_literal(".git/refs/heads/main"));
    add_target(directory, "packed-refs", string_literal(".git/packed-refs"));
    add_target(directory, "the configuration", string_literal(".git/config"));
    add_target(directory, "the git index", string_literal(".git/index"));
    add_object_target(directory, "the loose commit", "HEAD");
    add_object_target(directory, "the loose tree", "HEAD^{tree}");
    add_object_target(directory, "the loose blob", "HEAD:changes.txt");
    add_target(directory, "the pack", git(directory, "ls .git/objects/pack/*.pack"));
    add_target(directory, "the pack index file", git(directory, "ls .git/objects/pack/*.idx"));
    return directory;
}

// Notes what the whole repository shows against `base`.
static void truth_read(String directory, OracleBase base) {
    truth = {};
    truth_base = base;
    String revision = oracle_revision(directory, base);
    truth.base_commit_id = test_git_id(revision, GIT_SHA1_SIZE);
    for (uint32_t index = 0; index < DAMAGE_FILE_COUNT; index += 1) {
        truth.base_texts[index] = base_file_bytes(directory, string_to_c_string(revision, &git_arena), DAMAGE_FILES[index]);
    }
    oracle_expect_changes(directory, revision, ".");
    ASSERT(expected_change_count <= DAMAGE_CHANGE_LIMIT);
    for (uint32_t index = 0; index < expected_change_count; index += 1) truth.changes[index] = expected_changes[index];
    truth.change_count = expected_change_count;
}

static void target_write(const DamageTarget *target, String content, uint64_t file_size) {
    const char *path = test_c_string(target->path);
    int32_t descriptor = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (descriptor < 0 && chmod(path, 0644) == 0) descriptor = open(path, O_WRONLY | O_TRUNC);
    CHECK(descriptor >= 0);
    if (descriptor < 0) return;
    uint64_t written_size = 0;
    while (written_size < content.size) {
        ssize_t size = write(descriptor, content.data + written_size, content.size - written_size);
        if (size <= 0) break;
        written_size += (uint64_t)size;
    }
    CHECK(written_size == content.size);
    if (file_size > content.size) CHECK(ftruncate(descriptor, (off_t)file_size) == 0);
    CHECK(close(descriptor) == 0);
}

// Damages the file where it is, as a disk does: whoever holds it open reads the damage.
static const char *target_damage(const DamageTarget *target, DamageShape shape, uint64_t *random_state) {
    const char *path = test_c_string(target->path);
    const char *label = "";
    switch (shape) {
    case DamageShape::Empty: target_write(target, {}, 0); return "empty";
    case DamageShape::Enormous: target_write(target, target->content, DAMAGE_ENORMOUS_SIZE); return "enormous";
    case DamageShape::Directory: CHECK(unlink(path) == 0 && mkdir(path, 0755) == 0); return "a directory";
    case DamageShape::LinkToItself: CHECK(unlink(path) == 0 && symlink(path, path) == 0); return "a link to itself";
    case DamageShape::Random: {
        uint64_t used_size = git_arena.used_size;
        String damaged = test_damage_apply(target->content, random_state, &git_arena, &label);
        // A damage that changes nothing is none.
        if (string_equals(damaged, target->content)) damaged.size = damaged.size / 2;
        target_write(target, damaged, 0);
        arena_rewind(&git_arena, used_size);
        return label;
    }
    }
    return label;
}

static void target_restore(const DamageTarget *target) {
    const char *path = test_c_string(target->path);
    struct stat status;
    if (lstat(path, &status) == 0 && S_ISDIR(status.st_mode)) CHECK(rmdir(path) == 0);
    if (lstat(path, &status) == 0 && S_ISLNK(status.st_mode)) CHECK(unlink(path) == 0);
    target_write(target, target->content, 0);
    CHECK(chmod(path, target->mode) == 0);
}

static bool changes_are_shown(uint32_t project_index, const ExpectedChange *changes, uint32_t change_count) {
    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    if (shown.generation == 0 || shown.count != change_count) return false;
    for (uint32_t index = 0; index < change_count; index += 1) {
        bool is_shown = false;
        for (uint32_t shown_index = 0; shown_index < shown.count && !is_shown; shown_index += 1) {
            is_shown = shown.items[shown_index].kind == changes[index].kind &&
                       string_equals(shown.items[shown_index].path, changes[index].path);
        }
        if (!is_shown) return false;
    }
    return true;
}

// What the status line holds for the project and its active tab that tells the user of a problem:
// an item that says why there is no diff, or an item or a message in the warning or error color.
static bool problem_is_shown() {
    CHECK(run("wait"));
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        const StatusItem *item = &app.status_line.items[index];
        if (item->color == ThemeColor::WarningText) return true;
        if (string_starts_with({item->text, item->text_size}, string_literal("no diff"))) return true;
    }
    return status_line_message(&app).size > 0 && app.status_line.message_kind != MessageKind::Information;
}

static void print_shown(const char *phase) {
    CHECK(run("wait"));
    printf("      %-16s", phase);
    ProjectGitChangedFiles shown = project_git_changed_files(&app, app.active_project_index);
    if (shown.generation == 0) printf(" no list");
    if (shown.generation != 0) printf(" %u changed files", shown.count);
    // The items of the editor area follow those of the repository.
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        const StatusItem *item = &app.status_line.items[index];
        if (string_starts_with({item->text, item->text_size}, string_literal("line "))) break;
        printf(" [%.*s]", (int)item->text_size, (const char *)item->text);
    }
    String message = status_line_message(&app);
    if (message.size > 0) printf(" \"%.*s\"", (int)message.size, (const char *)message.data);
    printf("\n");
    fflush(stdout);
}

// The git program on the damaged repository: true when it lists the changed files without an error.
static bool git_lists_changes(String directory, String *revision) {
    *revision = {};
    if (test_git_status(&git_arena, directory, "git rev-parse --git-dir && git status --porcelain=v1") != 0) return false;
    bool has_commit = test_git_status(&git_arena, directory, "git rev-parse -q --verify HEAD") == 0;
    if (has_commit && test_git_status(&git_arena, directory, "git cat-file -e 'HEAD^{commit}'") != 0) return false;
    if (truth_base.kind != ProjectGitBaseKind::Head &&
        (!has_commit || test_git_status(&git_arena, directory, "git merge-base HEAD '%s%s'",
                                        oracle_ref_prefix(truth_base.ref_kind), truth_base.ref_name) != 0)) {
        return false;
    }
    *revision = oracle_revision(directory, truth_base);
    return test_git_status(&git_arena, directory, "git diff --name-status --no-renames %.*s -- .", (int)revision->size,
                           (const char *)revision->data) == 0;
}

// True when nothing the application shows of the repository is wrong, and a problem is shown where
// it shows less than the whole repository holds. With `is_git_asked`, what the git program says of
// the damaged repository is right as well.
static bool shown_is_honest(String directory, bool is_git_asked, const char *phase) {
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    uint64_t used_size = git_arena.used_size;
    bool is_honest = true;
    bool is_whole = true;
    bool is_confirmed = false;
    // The git program is asked only about what differs from the whole repository.
    bool is_git_answer_known = false;
    bool has_git_answer = false;
    String revision = {};

    ProjectGitChangedFiles shown = project_git_changed_files(&app, project_index);
    if (shown.generation == 0) {
        is_whole = false;
    } else if (!changes_are_shown(project_index, truth.changes, truth.change_count)) {
        is_whole = false;
        has_git_answer = is_git_asked && git_lists_changes(directory, &revision);
        is_git_answer_known = true;
        if (has_git_answer) oracle_expect_changes(directory, revision, ".");
        if (has_git_answer && changes_are_shown(project_index, expected_changes, expected_change_count)) {
            is_confirmed = true;
        } else {
            fprintf(stderr, "%s: the changed files are neither those of the whole repository nor those of git\n", phase);
            is_honest = false;
        }
    }
    for (uint32_t index = 0; index < DAMAGE_FILE_COUNT; index += 1) {
        uint32_t tab_index = tab_of(path_in(directory, DAMAGE_FILES[index]));
        if (tab_index == INVALID_INDEX) continue;
        const Tab *tab = &app.tabs[tab_index];
        if (tab->diff.base_kind == DiffBaseKind::None) {
            is_whole = false;
            continue;
        }
        const DiffBase *diff_base = project_git_tab_diff_base(&app, tab_index);
        String base_text = diff_base != nullptr ? document_bytes(&diff_base->document, &git_arena) : String{};
        String document_text = document_bytes(&app.documents[tab->document_index].document, &git_arena);
        bool is_base_true = diff_base != nullptr && string_equals(base_text, truth.base_texts[index]);
        if (!is_base_true) {
            is_whole = false;
            if (!is_git_answer_known) has_git_answer = is_git_asked && git_lists_changes(directory, &revision);
            is_git_answer_known = true;
        }
        if (!is_base_true && has_git_answer && tab->diff.base_kind == DiffBaseKind::Absent) {
            bool is_symbolic_link = false;
            is_confirmed = oracle_base_kind(directory, revision, DAMAGE_FILES[index], &is_symbolic_link).size == 0;
            if (is_confirmed) continue;
        }
        if (!is_base_true && has_git_answer && diff_base != nullptr) {
            char command[512];
            snprintf(command, sizeof(command), "git cat-file blob %.*s:'%s'", (int)revision.size,
                     (const char *)revision.data, DAMAGE_FILES[index]);
            String blob = {};
            is_base_true = test_git_command_run(&git_arena, directory, string_from_c_string(command), 1 << 20, &blob) == 0 &&
                           string_equals(base_text, blob);
            is_confirmed = is_base_true;
        }
        if (!is_base_true) {
            fprintf(stderr, "%s: the base text of %s is neither that of the whole repository nor that of git\n", phase,
                    DAMAGE_FILES[index]);
            is_honest = false;
        } else if (tab->diff.has_hunks &&
                   !hunks_turn_into(tab->diff.hunks.items, tab->diff.hunks.count, base_text, document_text)) {
            fprintf(stderr, "%s: the hunks of %s do not turn its base into its document\n", phase, DAMAGE_FILES[index]);
            is_honest = false;
        }
    }
    if (project_git->repository_state != ProjectGitRepositoryState::Open) is_whole = false;
    bool is_told = problem_is_shown();
    if (!is_whole && !is_confirmed && !is_told) {
        fprintf(stderr, "%s: less is shown than the repository holds, and nothing says why\n", phase);
        is_honest = false;
    }
    if (is_whole) whole_count += 1;
    if (!is_whole && is_confirmed) confirmed_count += 1;
    if (!is_whole && !is_confirmed && is_told) told_count += 1;
    if (!is_honest || getenv("CX_VERBOSE") != nullptr) print_shown(phase);
    arena_rewind(&git_arena, used_size);
    return is_honest;
}

// True when the application shows the whole repository again: the base, the list, both files.
static bool shown_is_whole(String directory) {
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    bool is_whole = project_git->repository_state == ProjectGitRepositoryState::Open &&
                    project_git->base_state == ProjectGitBaseState::Resolved && project_git->has_base_commit &&
                    git_object_id_equals(project_git->base_commit_id, truth.base_commit_id);
    if (!is_whole) fprintf(stderr, "the base is not that of the whole repository\n");
    if (is_whole && !changes_are_shown(project_index, truth.changes, truth.change_count)) {
        fprintf(stderr, "the changed files are not those of the whole repository\n");
        is_whole = false;
    }
    for (uint32_t index = 0; index < DAMAGE_FILE_COUNT && is_whole; index += 1) {
        uint32_t tab_index = tab_of(path_in(directory, DAMAGE_FILES[index]));
        is_whole = tab_index != INVALID_INDEX && tab_hunks_are_exact(tab_index, truth.base_texts[index]);
        if (!is_whole) fprintf(stderr, "%s has not its diff against the whole repository\n", DAMAGE_FILES[index]);
    }
    if (!is_whole || getenv("CX_VERBOSE") != nullptr) print_shown("whole again");
    return is_whole;
}

// Edits and saves a file of the project that git does not track, and compares the disk.
static bool editor_edits_and_saves(String directory) {
    uint32_t tab_index = open_file(directory, "untracked.txt");
    if (tab_index == INVALID_INDEX) return false;
    bool is_done = run("key Command+Down\ntext typed\nkey Return\nkey Command+S\nwait");
    uint64_t used_size = git_arena.used_size;
    const AppDocument *entry = &app.documents[app.tabs[tab_index].document_index];
    String text = document_bytes(&entry->document, &git_arena);
    is_done = is_done && string_ends_with(text, string_literal("typed\n")) &&
              test_file_equals(path_in(directory, "untracked.txt"), text);
    arena_rewind(&git_arena, used_size);
    // The file that the checks look at is the active one again.
    open_file(directory, DAMAGE_FILES[0]);
    return is_done;
}

static void look(String directory) {
    uint64_t start_nanoseconds = time_now_nanoseconds();
    oracle_settle(project_of(directory));
    slowest_look_nanoseconds = maximum(slowest_look_nanoseconds, time_now_nanoseconds() - start_nanoseconds);
}

static void damage_application_begin(String directory) {
    uint64_t start_nanoseconds = time_now_nanoseconds();
    app_begin(900, 500, 2.0f, &directory, 1);
    CHECK(choose_base(project_of(directory), truth_base.kind, truth_base.ref_kind, truth_base.ref_name));
    for (uint32_t index = DAMAGE_FILE_COUNT; index > 0; index -= 1) open_file(directory, DAMAGE_FILES[index - 1]);
    slowest_look_nanoseconds = maximum(slowest_look_nanoseconds, time_now_nanoseconds() - start_nanoseconds);
}

// One damage of one file: while the application shows the repository, then for an application that
// starts with it, then whole again.
static void check_damage(String directory, const DamageTarget *target, DamageShape shape, uint64_t *random_state) {
    uint64_t failure_count = test_failure_count;
    const char *label = target_damage(target, shape, random_state);
    // The git program is not asked where it would read gigabytes, nor about a damaged git index,
    // which it does not check and writes again.
    bool is_git_asked = shape != DamageShape::Enormous && !string_ends_with(target->path, string_literal("/index"));
    if (getenv("CX_VERBOSE") != nullptr) {
        printf("    %s, %s\n", target->name, label);
        fflush(stdout);
    }
    look(directory);
    CHECK(shown_is_honest(directory, is_git_asked, "while it runs"));
    CHECK(editor_edits_and_saves(directory));
    app_end();
    damage_application_begin(directory);
    CHECK(shown_is_honest(directory, is_git_asked, "started with it"));
    CHECK(editor_edits_and_saves(directory));
    target_restore(target);
    look(directory);
    CHECK(shown_is_whole(directory));
    if (test_failure_count != failure_count) {
        printf("  failed with %s %s\n", target->name, label);
        fflush(stdout);
    }
}

// Damages the files whose bit is set in `target_mask`, one after the other, in every shape and
// `random_count` times at random.
static void test_damage(String directory, OracleBase base, uint32_t target_mask, uint64_t seed, uint32_t random_count) {
    truth_read(directory, base);
    damage_application_begin(directory);
    CHECK(project_is_expected(directory, base) && shown_is_whole(directory));
    whole_count = 0;
    confirmed_count = 0;
    told_count = 0;
    slowest_look_nanoseconds = 0;
    uint64_t random_state = seed;
    uint32_t damaged_target_count = 0;
    for (uint32_t target_index = 0; target_index < target_count; target_index += 1) {
        const DamageTarget *target = &targets[target_index];
        if ((target_mask >> target_index & 1) == 0) continue;
        damaged_target_count += 1;
        for (uint32_t shape = 0; shape < (uint32_t)DamageShape::Random; shape += 1) {
            check_damage(directory, target, (DamageShape)shape, &random_state);
        }
        for (uint32_t round = 0; round < random_count; round += 1) {
            check_damage(directory, target, DamageShape::Random, &random_state);
        }
    }
    // The repository is as the git program made it, and the application shows it so.
    CHECK(test_git_status(&git_arena, directory, "git fsck --strict") == 0);
    CHECK(project_is_expected(directory, base));
    CHECK(used_repository_count() == 1 && used_base_count() == 1);
    app_end();
    printf("  %u damages of %u files, each looked at twice: all is shown after %u looks, what git says of the damaged "
           "repository after %u, a problem after %u\n",
           damaged_target_count * ((uint32_t)DamageShape::Random + random_count), damaged_target_count, whole_count,
           confirmed_count, told_count);
    printf("  the slowest start or look after a damage: %.0f ms\n", (double)slowest_look_nanoseconds / 1e6);
}

static const DamageTarget *target_named(const char *name) {
    for (uint32_t index = 0; index < target_count; index += 1) {
        if (string_equals(string_from_c_string(targets[index].name), string_from_c_string(name))) return &targets[index];
    }
    ASSERT(false);
    return nullptr;
}

// A base that cannot be read is said once and read again when something asks for it: a change of
// the git directory, the window getting the focus. The timer does not ask: while nothing changes,
// a repository that stays damaged costs a look at HEAD and no more.
static void test_unreadable_base_is_read_again(String directory) {
    truth_read(directory, ORACLE_HEAD);
    const DamageTarget *tree = target_named("the loose tree");
    const DamageTarget *blob = target_named("the loose blob");
    target_damage(tree, DamageShape::Empty, nullptr);
    damage_application_begin(directory);
    uint32_t project_index = project_of(directory);
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(project_git->base_state == ProjectGitBaseState::Failed && project_git->problem == ProjectGitProblem::Unreadable);
    CHECK(message_is("damage: no diff, the base could not be read: it is damaged"));
    CHECK(run("wait") && status_has_item("no diff: the base is unreadable"));

    // Asked again and unreadable as before: nothing is said twice, and the item stays in every frame.
    status_line_set_message(&app, MessageKind::Information, string_literal(""));
    PlatformEvent event = {};
    event.kind = PlatformEventKind::WindowFocus;
    app_run_frame(&app, &event, 1);
    event.is_focused = true;
    app_run_frame(&app, &event, 1);
    for (uint32_t frame = 0; frame < 64; frame += 1) {
        app.is_draw_needed = true;
        app_run_frame(&app, nullptr, 0);
        CHECK(status_has_item("no diff: the base is unreadable") && !status_has_item("comparing"));
    }
    app_run_until_idle(&app);
    CHECK(project_git->base_state == ProjectGitBaseState::Failed && message_is(""));
    CHECK(run("wait") && status_has_item("no diff: the base is unreadable"));

    // The file is whole again. What the timer asks for reads HEAD and nothing else.
    target_restore(tree);
    app.projects[project_index].git.is_check_wanted = true;
    app_run_until_idle(&app);
    CHECK(project_git->base_state == ProjectGitBaseState::Failed && project_git->check_job_index == INVALID_INDEX);
    // The watch of the git directory reports the file.
    platform_test_add_watch_change(app.projects[project_index].watch_id, string_literal(".git/objects"), false);
    pump_events(50);
    CHECK(shown_is_whole(directory) && message_is(""));

    // The same for the file of a tab at the base.
    app_end();
    target_damage(blob, DamageShape::Empty, nullptr);
    damage_application_begin(directory);
    project_index = project_of(directory);
    uint32_t tab_index = tab_of(path_in(directory, DAMAGE_FILES[0]));
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab->git.problem == ProjectGitProblem::Unreadable && tab->diff.base_kind == DiffBaseKind::None);
    CHECK(message_is("changes.txt: no diff, the base could not be read: it is damaged"));
    status_line_set_message(&app, MessageKind::Information, string_literal(""));
    notice();
    CHECK(tab->git.problem == ProjectGitProblem::Unreadable && message_is(""));
    CHECK(run("wait") && status_has_item("no diff: the base is unreadable"));
    target_restore(blob);
    app.projects[project_index].git.is_check_wanted = true;
    app_run_until_idle(&app);
    CHECK(tab->git.problem == ProjectGitProblem::Unreadable);
    platform_test_add_watch_change(app.projects[project_index].watch_id, string_literal(".git/objects"), false);
    pump_events(50);
    CHECK(shown_is_whole(directory) && message_is(""));
    app_end();
}

int main() {
    platform_test_silence_watches(true);
    project_git_tests_begin();
    bool is_soak = getenv("CX_SOAK") != nullptr;
    uint32_t random_count = is_soak ? 200 : (uint32_t)test_git_scale(4, 1);
    String directory = damage_repository_create();
    // From here on the git program as the oracle only looks: `git status` does not refresh the git
    // index of the fixture.
    setenv("GIT_OPTIONAL_LOCKS", "0", 1);
    test_damage(directory, ORACLE_HEAD, UINT32_MAX, 0xDA3A6E, random_count);
    end_test("damage, base HEAD");
    // A base that is read from packed-refs and from the pack alone, and a tag that is peeled there:
    // in the ordinary run only the files that these bases read otherwise than HEAD does.
    uint32_t target_mask =
        is_soak ? UINT32_MAX
                : 1u << TARGET_BRANCH_REF | 1u << TARGET_PACKED_REFS | 1u << TARGET_PACK | 1u << TARGET_PACK_INDEX_FILE;
    test_damage(directory, oracle_tip(GitRefKind::LocalBranch, "old"), target_mask, 0xDA3A6F, random_count);
    end_test("damage, base a packed branch");
    test_damage(directory, oracle_merge_base(GitRefKind::Tag, "v1"), target_mask, 0xDA3A70, random_count);
    end_test("damage, base the merge base with a tag");
    test_unreadable_base_is_read_again(directory);
    end_test("an unreadable base is read again");
    project_git_tests_end();
    return test_finish("app_git_oracle_damage");
}
