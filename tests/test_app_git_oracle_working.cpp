#include "test_app_git_oracle.h"

// While the user works: git commands beside the editor, each with a document of the repository
// open, without and with unsaved changes, and compared with HEAD, with the tip of a branch and with
// a merge base. After every command the application settles on what the git program says.

static const char *const NOTES = "notes.txt";

static uint64_t slowest_settle_nanoseconds;
static const char *slowest_settle_label = "";

// main with three commits; `stable` at the first; and from the first: `pick` with one commit to
// cherry-pick, `twenty` with twenty commits to rebase, `conflict` with a change of a line that
// main changes too. From the tip of main: `feature`, where notes.txt differs, and `same-notes`,
// where only another file does.
static String working_repository_create(const char *name) {
    String directory = repository_create(name, "");
    git(directory, "git config gc.auto 0 && mkdir -p src build");
    write_file(directory, ".gitignore", "build/\n*.log\n");
    write_numbered_lines(directory, NOTES, 40, 0, "");
    write_file(directory, "other.txt", "other\n");
    write_file(directory, "src/main.c", "int main() {\n    return 0;\n}\n");
    commit_all(directory, "first");
    git(directory, "git branch stable");

    git(directory, "git checkout -q -b pick && sed -i '' -e '31s/$/ picked/' %s && git commit -q -a -m pick", NOTES);
    git(directory, "git checkout -q -b twenty stable");
    for (uint32_t index = 0; index < 20; index += 1) {
        if (index % 5 == 0) git(directory, "sed -i '' -e '%us/$/ twenty/' %s", 6 + 2 * index, NOTES);
        git(directory, "echo 'twenty %u' >> twenty.txt && git add -A && git commit -q -m 'twenty %u'", index, index);
    }
    git(directory,
        "git checkout -q -b conflict stable && sed -i '' -e '12s/$/ conflict/' %s && git commit -q -a -m conflict", NOTES);

    git(directory, "git checkout -q main");
    write_numbered_lines(directory, NOTES, 40, 11, " second");
    commit_all(directory, "second");
    write_file(directory, "other.txt", "other\nthird\n");
    commit_all(directory, "third");
    git(directory, "git checkout -q -b feature");
    write_numbered_lines(directory, NOTES, 44, 7, " feature");
    commit_all(directory, "feature");
    git(directory, "git checkout -q -b same-notes main");
    write_file(directory, "other.txt", "other\nthird\nsame notes\n");
    commit_all(directory, "same notes");
    git(directory, "git checkout -q main && git tag start-main main && git tag start-twenty twenty");
    write_file(directory, "build/output.o", "ignored\n");
    write_file(directory, "untracked.txt", "untracked\n");
    return directory;
}

static void settle(uint32_t project_index, const char *label) {
    uint64_t start_nanoseconds = time_now_nanoseconds();
    oracle_settle(project_index);
    uint64_t elapsed_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    if (elapsed_nanoseconds > slowest_settle_nanoseconds) {
        slowest_settle_nanoseconds = elapsed_nanoseconds;
        slowest_settle_label = label;
    }
    if (getenv("CX_VERBOSE") != nullptr) printf("    %-52s settles in %6.1f ms\n", label, (double)elapsed_nanoseconds / 1e6);
}

// The tab of notes.txt holds `unsaved_text`, which is not on disk; its base is the file at
// `revision`, and its hunks are those `git diff --no-index` finds between that and the text.
static bool unsaved_notes_are_expected(String directory, String revision, String unsaved_text) {
    uint32_t tab_index = open_file(directory, NOTES);
    if (tab_index == INVALID_INDEX) return false;
    const Tab *tab = &app.tabs[tab_index];
    uint64_t used_size = git_arena.used_size;
    String document_text = document_bytes(&app.documents[tab->document_index].document, &git_arena);
    bool is_equal = app_document_is_unsaved(&app, tab->document_index) && string_equals(document_text, unsaved_text);
    if (!is_equal) fprintf(stderr, "the unsaved text of %s is not what was typed\n", NOTES);
    char command[2048];
    snprintf(command, sizeof(command), "git cat-file blob %.*s:%s", (int)revision.size, (const char *)revision.data, NOTES);
    String blob = git_bytes(directory, command, 1 << 20);
    const DiffBase *diff_base = project_git_tab_diff_base(&app, tab_index);
    String base_text = diff_base != nullptr ? document_bytes(&diff_base->document, &git_arena) : String{};
    if (diff_base == nullptr || !string_equals(base_text, blob)) {
        fprintf(stderr, "the base text of %s is not the blob of git\n", NOTES);
        is_equal = false;
    }
    CHECK(test_file_write(test_path(&files, "unsaved-base"), blob));
    CHECK(test_file_write(test_path(&files, "unsaved-document"), document_text));
    const char *diff_command = "git diff --no-index --no-color --no-ext-diff --text -U0 unsaved-base unsaved-document | "
                               "grep -a -o '^@@ [^@]*@@' || true";
    if (is_equal) {
        OracleHunks result = oracle_compare_hunks_with(tab_index, files.directory, diff_command, NOTES, blob, document_text);
        is_equal = result != OracleHunks::Different &&
                   hunks_turn_into(tab->diff.hunks.items, tab->diff.hunks.count, blob, document_text);
        if (!is_equal) fprintf(stderr, "the hunks of the unsaved %s are not those of git diff\n", NOTES);
    }
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

static bool tab_holds_file(uint32_t tab_index, String directory, const char *name) {
    uint64_t used_size = git_arena.used_size;
    String in_memory = document_bytes(&app.documents[app.tabs[tab_index].document_index].document, &git_arena);
    bool is_equal = test_file_equals(path_in(directory, name), in_memory);
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

// Everything the application shows of the project against `base`, compared with the git program.
// `unsaved_text` is what the tab of notes.txt holds unsaved; without it (no data) the tab holds the
// file on disk.
static bool working_is_expected(String directory, OracleBase base, String unsaved_text, const char *label) {
    uint32_t project_index = project_of(directory);
    uint64_t used_size = git_arena.used_size;
    String revision = oracle_revision(directory, base);
    bool is_equal = oracle_head_is_expected(project_index, directory);
    is_equal = oracle_base_is_expected(project_index, directory, revision) && is_equal;
    is_equal = oracle_changed_files_are_expected(project_index, directory, revision, ".") && is_equal;
    OracleHunks hunks_result = OracleHunks::Equal;
    uint32_t other_tab_index = oracle_check_file(directory, revision, "other.txt", &hunks_result);
    is_equal = other_tab_index != INVALID_INDEX && tab_holds_file(other_tab_index, directory, "other.txt") && is_equal;
    if (unsaved_text.data != nullptr) {
        is_equal = unsaved_notes_are_expected(directory, revision, unsaved_text) && is_equal;
    } else {
        uint32_t tab_index = oracle_check_file(directory, revision, NOTES, &hunks_result);
        is_equal = tab_index != INVALID_INDEX && tab_holds_file(tab_index, directory, NOTES) && is_equal;
    }
    if (!is_equal) fprintf(stderr, "after: %s\n", label);
    arena_rewind(&git_arena, used_size);
    return is_equal;
}

struct WorkingStep {
    const char *label;
    const char *command;
    bool is_failing;   // the command stops at a conflict
};

static const WorkingStep WORKING_STEPS[] = {
    {"commit", "git commit -q -a --allow-empty -m work", false},
    {"commit --amend", "echo amended >> other.txt && git commit -q -a --amend -m amended", false},
    {"checkout of a branch where the file differs", "git checkout -q feature", false},
    {"checkout back", "git checkout -q main", false},
    {"checkout of a branch where the file is the same", "git checkout -q same-notes", false},
    {"checkout back again", "git checkout -q main", false},
    {"reset --hard", "git reset -q --hard HEAD~1", false},
    {"stash", "sed -i '' -e '5s/$/ stashed/' notes.txt && echo scratch > scratch.txt && git stash -q -u", false},
    {"stash pop", "git stash pop -q", false},
    {"checkout of the paths and clean", "git checkout -q -- . && git clean -q -f -d", false},
    {"rebase of twenty commits", "git checkout -q twenty && git rebase -q main", false},
    {"checkout after the rebase", "git checkout -q main", false},
    {"merge with a conflict", "git merge -q conflict", true},
    {"merge --abort", "git merge --abort", false},
    {"cherry-pick", "git cherry-pick pick >/dev/null", false},
    {"reset to the start", "git reset -q --hard start-main && git branch -q -f twenty start-twenty", false},
};

static void test_commands_beside(String directory, OracleBase base, bool is_unsaved) {
    app_begin(900, 500, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(choose_base(project_index, base.kind, base.ref_kind, base.ref_name));
    open_file(directory, "other.txt");
    uint32_t tab_index = open_file(directory, NOTES);
    const AppDocument *entry = &app.documents[app.tabs[tab_index].document_index];
    String unsaved_text = {};
    CHECK(working_is_expected(directory, base, unsaved_text, "opening"));

    // The user's own work: typed and saved, or typed and left unsaved for all that follows.
    CHECK(run("key Command+Down\ntext typed by the user\nkey Return\nwait"));
    if (is_unsaved) {
        unsaved_text = document_bytes(&entry->document, &files.arena);
    } else {
        CHECK(run("key Command+S\nwait"));
    }
    settle(project_index, "typing");
    CHECK(working_is_expected(directory, base, unsaved_text, "typing"));

    for (const WorkingStep &step : WORKING_STEPS) {
        int32_t status = test_git_status(&git_arena, directory, "%s", step.command);
        CHECK((status != 0) == step.is_failing);
        settle(project_index, step.label);
        CHECK(working_is_expected(directory, base, unsaved_text, step.label));
        // What the user typed is never lost to what git does on disk.
        CHECK(app_document_is_unsaved(&app, app.tabs[tab_index].document_index) == is_unsaved);
    }
    if (!is_unsaved && base.kind == ProjectGitBaseKind::Head) save_frame("working-after-reset");
    app_end();
    git(directory, "git clean -q -f -d && git status --porcelain");
}

int main() {
    platform_test_silence_watches(true);
    project_git_tests_begin();
    String directory = working_repository_create("working");
    const OracleBase bases[] = {ORACLE_HEAD, oracle_tip(GitRefKind::LocalBranch, "stable"),
                                oracle_merge_base(GitRefKind::LocalBranch, "main")};
    const char *const base_names[] = {"HEAD", "the tip of a branch", "a merge base"};
    for (uint32_t index = 0; index < 3; index += 1) {
        for (uint32_t is_unsaved = 0; is_unsaved < 2; is_unsaved += 1) {
            test_commands_beside(directory, bases[index], is_unsaved != 0);
            char name[96];
            snprintf(name, sizeof(name), "commands beside, base %s%s", base_names[index],
                     is_unsaved != 0 ? ", unsaved" : "");
            end_test(name);
        }
    }
    printf("  the slowest settling after a command: %.1f ms (%s)\n", (double)slowest_settle_nanoseconds / 1e6,
           slowest_settle_label);
    project_git_tests_end();
    return test_finish("app_git_oracle_working");
}
