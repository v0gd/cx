#include <time.h>

#include "platform/platform_test.h"
#include "test_app_project_git_model.h"

// What git commands change beside the editor, noticed through the watches alone: every change is
// reported to the watches the project holds, as the system would, and the frames that follow must
// end with what git says. How long that takes is printed, not judged.

static const char *FILE_NAME = "notes.txt";

static uint64_t thread_cpu_nanoseconds() {
    struct timespec time = {};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time);
    return (uint64_t)time.tv_sec * 1000000000ull + (uint64_t)time.tv_nsec;
}

// Tells every watch of the project that everything below it changed.
static void report_changes(uint32_t project_index) {
    const Project *project = &app.projects[project_index];
    if (project->watch_id != INVALID_INDEX) platform_test_add_watch_change(project->watch_id, {}, true);
    for (uint32_t index = 0; index < PROJECT_GIT_WATCH_LIMIT; index += 1) {
        if (project->git.has_watches && project->git.watch_ids[index] != INVALID_INDEX)
            platform_test_add_watch_change(project->git.watch_ids[index], {}, true);
    }
}

struct Settling {
    uint32_t frame_count;
    uint64_t wall_nanoseconds;
    uint64_t main_cpu_nanoseconds;
};

// Runs frames with the events that are there until the application is idle and no event is left.
static Settling settle() {
    static PlatformEvent events[64];
    Settling settling = {};
    uint64_t start_nanoseconds = time_now_nanoseconds();
    uint64_t start_cpu_nanoseconds = thread_cpu_nanoseconds();
    uint32_t quiet_round_count = 0;
    while (quiet_round_count < 2) {
        uint32_t event_count = platform_wait_events(events, minimum<uint32_t>(app_event_capacity(&app), 64), 0.0);
        uint32_t change_count = 0;
        for (uint32_t index = 0; index < event_count; index += 1) {
            change_count += events[index].kind == PlatformEventKind::DirectoryChange ? 1 : 0;
        }
        app_run_frame(&app, events, event_count);
        settling.frame_count += 1;
        app_run_until_idle(&app);
        quiet_round_count = change_count == 0 ? quiet_round_count + 1 : 0;
    }
    settling.wall_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
    settling.main_cpu_nanoseconds = thread_cpu_nanoseconds() - start_cpu_nanoseconds;
    return settling;
}

static void print_settling(const char *label, Settling settling) {
    printf("  %-58s %8.1f ms, %.2f ms of them on the main loop thread\n", label, (double)settling.wall_nanoseconds / 1e6,
           (double)settling.main_cpu_nanoseconds / 1e6);
}

static Settling notice_through_watches(uint32_t project_index) {
    report_changes(project_index);
    return settle();
}

// True when the project compares with `revision` and the tab shows what git shows against it.
static bool is_right(uint32_t project_index, uint32_t tab_index, String directory, const char *revision, const char *step) {
    const Tab *tab = &app.tabs[tab_index];
    bool is_settled = tab->git.load_job_index == INVALID_INDEX && tab->git.compute_job_index == INVALID_INDEX &&
                      tab->git.next_diff_base_index == INVALID_INDEX && !tab->diff.needs_compute;
    bool is_base = base_commit_is(project_index, directory, revision) && base_files_are(project_index, directory, revision);
    bool is_tab = is_settled && tab_matches_base(tab_index, directory, revision, FILE_NAME);
    bool is_saved = !app_document_is_unsaved(&app, tab->document_index);
    bool is_like_git = !is_saved || tab_hunks_equal_git_diff(tab_index, directory, revision, FILE_NAME);
    if (!(is_base && is_tab && is_like_git))
        fprintf(stderr, "after %s: base %d, tab %d, like git %d (against %s)\n", step, is_base, is_tab, is_like_git,
                revision);
    return is_base && is_tab && is_like_git;
}

static String repository_with_notes(const char *name, const char *init_options) {
    String directory = repository_create(name, init_options);
    write_file(directory, FILE_NAME, "alpha\nbeta\ngamma\ndelta\nepsilon\n");
    write_file(directory, "other.txt", "other\n");
    commit_all(directory, "first");
    return directory;
}

static void test_commands_beside() {
    String directory = repository_with_notes("beside", "");
    git(directory, "git config gc.auto 0");
    app_begin(900, 500, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, FILE_NAME);
    CHECK(app.projects[project_index].git.has_watches);
    CHECK(run("key Down\ntext changed \nkey Command+S\nwait"));
    CHECK(is_right(project_index, tab_index, directory, "HEAD", "opening"));

    commit_all(directory, "second");
    print_settling("a commit", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, directory, "HEAD", "a commit") && app.tabs[tab_index].diff.hunks.count == 0);

    git(directory, "git commit -q --amend -m 'second, reworded'");
    print_settling("an amended commit with the same tree", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, directory, "HEAD", "an amend with the same tree"));
    git(directory, "echo more >> other.txt && git commit -q -a --amend -m 'second, with more'");
    print_settling("an amended commit with another tree", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, directory, "HEAD", "an amend with another tree"));

    // A branch with other lines in the file: the document is loaded again by the core.
    git(directory, "git checkout -q -b topic && sed -i '' -e '1s/$/ on topic/' %s && git commit -q -a -m topic", FILE_NAME);
    print_settling("a new branch with a commit", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, directory, "HEAD", "a commit on a new branch") && status_has_item("topic"));
    git(directory, "git checkout -q main");
    print_settling("a checkout of another branch", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, directory, "HEAD", "a checkout") && status_has_item("main"));

    git(directory, "git checkout -q --detach HEAD~1");
    print_settling("a detached HEAD", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, directory, "HEAD", "detaching HEAD"));
    CHECK(status_item_starting_with("detached ") != nullptr);
    git(directory, "git checkout -q main");
    notice_through_watches(project_index);

    // Refs and objects are packed and the loose ones removed while the diff is shown.
    CHECK(run("key Command+Down\ntext unsaved line\nwait"));
    git(directory, "git gc -q --prune=now && git repack -q -a -d && git pack-refs --all --prune");
    CHECK(test_git_status(&git_arena, directory, "test -f .git/refs/heads/main") != 0);
    print_settling("gc, repack and pack-refs", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, directory, "HEAD", "gc"));
    // A base that only the packed refs name, read for the first time now.
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::LocalBranch, "topic"));
    CHECK(is_right(project_index, tab_index, directory, "topic", "choosing a packed ref"));

    // The branch that is the base is removed and comes back at another commit.
    git(directory, "git branch -q -D topic");
    print_settling("the base branch removed", notice_through_watches(project_index));
    CHECK(app.projects[project_index].git.base_state == ProjectGitBaseState::Failed);
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    CHECK(status_has_item("no diff: the base ref is gone") && app.tabs[tab_index].diff.base_kind == DiffBaseKind::None);
    git(directory, "git branch -q topic HEAD~1");
    print_settling("the base branch made again", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, directory, "topic", "the branch coming back"));
    CHECK(choose_base(project_index, ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""));
    CHECK(run("key Command+Z\nkey Command+Z\nwait"));
    app_end();
    end_test("commands_beside");
}

// A rebase of twenty commits runs while the editor looks at the repository again and again.
static void test_rebase_of_twenty_commits() {
    String directory = repository_with_notes("rebase", "");
    git(directory, "git config gc.auto 0 && git checkout -q -b topic");
    for (uint32_t index = 0; index < 20; index += 1) {
        git(directory, "echo 'topic %u' >> other.txt && git commit -q -a -m 'topic %u'", index, index);
    }
    git(directory,
        "git checkout -q main && sed -i '' -e '3s/$/ on main/' %s && git commit -q -a -m 'main moves' && "
        "git checkout -q topic",
        FILE_NAME);
    app_begin(900, 500, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, FILE_NAME);
    CHECK(is_right(project_index, tab_index, directory, "HEAD", "opening"));

    // Started beside the editor; it ends by itself.
    git(directory, "(git rebase -q main > /dev/null 2>&1 &)");
    uint64_t start_nanoseconds = time_now_nanoseconds();
    uint32_t round_count = 0;
    uint64_t seen_generation = app.projects[project_index].git.base_generation;
    uint32_t base_count = 0;
    bool is_over = false;
    while (!is_over && time_now_nanoseconds() - start_nanoseconds < 120000000000ull) {
        is_over = test_git_status(
                      &git_arena, directory,
                      "test ! -d .git/rebase-merge && test ! -d .git/rebase-apply && test ! -f .git/index.lock && "
                      "test \"$(git rev-parse --abbrev-ref HEAD)\" = topic && "
                      "test \"$(git rev-list --count main..topic)\" = 20 && git merge-base --is-ancestor main topic") == 0;
        notice_through_watches(project_index);
        if (app.projects[project_index].git.base_generation != seen_generation) base_count += 1;
        seen_generation = app.projects[project_index].git.base_generation;
        // Whatever commit the editor saw last, the tab describes its document against a base.
        const DiffBase *diff_base = project_git_tab_diff_base(&app, tab_index);
        if (diff_base != nullptr) {
            uint64_t used_size = git_arena.used_size;
            CHECK(tab_hunks_are_exact(tab_index, document_bytes(&diff_base->document, &git_arena)));
            arena_rewind(&git_arena, used_size);
        }
        round_count += 1;
    }
    CHECK(is_over);
    printf("  the rebase of 20 commits took %.0f ms, with %u looks and %u bases on the way\n",
           (double)(time_now_nanoseconds() - start_nanoseconds) / 1e6, round_count, base_count);
    print_settling("the last look after the rebase", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, directory, "HEAD", "the rebase") && status_has_item("topic"));
    project_git_request_changed_files(&app, project_index);
    notice_through_watches(project_index);
    CHECK(changed_files_equal_status(project_index, directory, "."));
    app_end();
    end_test("rebase_of_twenty_commits");
}

// The first commit, a git directory outside the project, a linked work tree, and a git directory
// that goes away and comes back.
static void test_places_of_the_git_directory() {
    String fresh = repository_create("fresh", "");
    write_file(fresh, FILE_NAME, "alpha\nbeta\n");
    app_begin(900, 500, 1.0f, &fresh, 1);
    uint32_t project_index = project_of(fresh);
    uint32_t tab_index = open_file(fresh, FILE_NAME);
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    CHECK(status_has_item("base: HEAD (no commit yet)") && status_has_item("not in the base"));
    commit_all(fresh, "first");
    print_settling("the first commit", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, fresh, "HEAD", "the first commit"));

    // The git directory goes away and comes back.
    String saved = test_path(&files, "saved-git-directory");
    git(fresh, "mv .git '%s'", test_c_string(saved));
    print_settling("the git directory removed", notice_through_watches(project_index));
    CHECK(app.projects[project_index].git.repository_state == ProjectGitRepositoryState::Absent);
    CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None && used_repository_count() == 0 &&
          used_base_count() == 0);
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    CHECK(status_has_item("no diff: no repository") && message_is("fresh: no diff, the repository is gone"));
    git(fresh, "mv '%s' .git", test_c_string(saved));
    // Nothing watches for it but the watch of the project.
    print_settling("the git directory back", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, fresh, "HEAD", "the git directory coming back"));
    app_end();

    // A git directory outside the project.
    String outside = test_path(&files, "outside-git-directory");
    String separate = test_path(&files, "separate");
    CHECK(mkdir(test_c_string(separate), 0755) == 0);
    separate = git(separate, "pwd -P");
    git(separate, "git init -q -b main --separate-git-dir '%s' .", test_c_string(outside));
    write_file(separate, FILE_NAME, "alpha\nbeta\ngamma\n");
    commit_all(separate, "first");
    app_begin(900, 500, 1.0f, &separate, 1);
    project_index = project_of(separate);
    tab_index = open_file(separate, FILE_NAME);
    CHECK(is_right(project_index, tab_index, separate, "HEAD", "opening with a git directory outside"));
    CHECK(run("key Down\ntext changed \nkey Command+S\nwait"));
    commit_all(separate, "second");
    print_settling("a commit with the git directory outside", notice_through_watches(project_index));
    CHECK(is_right(project_index, tab_index, separate, "HEAD", "a commit with a git directory outside"));
    CHECK(app.tabs[tab_index].diff.hunks.count == 0);

    // A linked work tree of it, as a second project.
    String linked = test_path(&files, "linked");
    git(separate, "git worktree add -q -b side '%s'", test_c_string(linked));
    linked = git(linked, "pwd -P");
    open_path(linked);
    uint32_t linked_index = project_of(linked);
    uint32_t linked_tab_index = open_file(linked, FILE_NAME);
    CHECK(is_right(linked_index, linked_tab_index, linked, "HEAD", "opening a linked work tree"));
    git(linked, "sed -i '' -e '2s/$/ on side/' %s && git commit -q -a -m side", FILE_NAME);
    print_settling("a commit in a linked work tree", notice_through_watches(linked_index));
    CHECK(is_right(linked_index, linked_tab_index, linked, "HEAD", "a commit in a linked work tree"));
    // The other project still compares with its own HEAD.
    notice_through_watches(project_index);
    CHECK(is_right(project_index, tab_index, separate, "HEAD", "a commit in the other work tree"));
    app_end();
    end_test("places_of_the_git_directory");
}

// While git holds index.lock the list of the changed files is not replaced by one that may mix
// two states; it is when the lock is gone.
static void test_index_lock() {
    String directory = repository_with_notes("locked", "");
    app_begin(900, 500, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    open_file(directory, FILE_NAME);
    project_git_request_changed_files(&app, project_index);
    notice_through_watches(project_index);
    CHECK(changed_files_equal_status(project_index, directory, ".") &&
          project_git_changed_files(&app, project_index).count == 0);

    git(directory, "touch .git/index.lock && echo changed >> other.txt && echo new > untracked.txt");
    project_git_request_changed_files(&app, project_index);
    print_settling("a run of the changed files under index.lock", notice_through_watches(project_index));
    // What was listed before stays: nothing.
    CHECK(project_git_changed_files(&app, project_index).count == 0);
    git(directory, "rm .git/index.lock");
    project_git_request_changed_files(&app, project_index);
    print_settling("the run after the lock is gone", notice_through_watches(project_index));
    CHECK(changed_files_equal_status(project_index, directory, ".") &&
          project_git_changed_files(&app, project_index).count == 2);
    app_end();
    end_test("index_lock");
}

struct PartJobCounts {
    uint32_t check_count;
    uint32_t other_count;
};

// The jobs of the part that are under way.
static PartJobCounts part_job_counts() {
    PartJobCounts counts = {};
    for (uint32_t position = 0; position < app.project_count; position += 1) {
        const ProjectGit *git = &app.projects[app.project_order[position]].git;
        counts.check_count += git->check_job_index != INVALID_INDEX ? 1 : 0;
        counts.other_count += git->open_job_index != INVALID_INDEX ? 1 : 0;
        counts.other_count += git->resolve_job_index != INVALID_INDEX ? 1 : 0;
        counts.other_count += git->list_job_index != INVALID_INDEX ? 1 : 0;
    }
    for (uint32_t tab_index = 0; tab_index < APP_TAB_LIMIT; tab_index += 1) {
        const Tab *tab = &app.tabs[tab_index];
        if (!tab->is_used) continue;
        counts.other_count += tab->git.load_job_index != INVALID_INDEX ? 1 : 0;
        counts.other_count += tab->git.compute_job_index != INVALID_INDEX ? 1 : 0;
    }
    counts.other_count += app.git_tables.base_picker.is_listing ? 1 : 0;
    return counts;
}

// A look at HEAD and the base ref, which is what the timer and the focus ask for: one job per
// project and nothing else when nothing changed.
static void test_cost_of_a_look() {
    constexpr uint32_t PROJECT_COUNT = 16;
    static String directories[PROJECT_COUNT];
    for (uint32_t index = 0; index < PROJECT_COUNT; index += 1) {
        char name[32];
        snprintf(name, sizeof(name), "idle-%u", index);
        directories[index] = repository_with_notes(name, "");
    }
    uint32_t counts[2] = {1, PROJECT_COUNT};
    for (uint32_t pass = 0; pass < 2; pass += 1) {
        app_begin(900, 500, 1.0f, directories, counts[pass]);
        open_file(directories[0], FILE_NAME);
        app_run_until_idle(&app);
        uint64_t generations[PROJECT_COUNT];
        for (uint32_t index = 0; index < counts[pass]; index += 1) {
            generations[index] = app.projects[project_of(directories[index])].git.base_generation;
        }
        constexpr uint32_t ROUND_COUNT = 50;
        uint64_t start_nanoseconds = time_now_nanoseconds();
        uint64_t start_cpu_nanoseconds = thread_cpu_nanoseconds();
        uint32_t frame_count = 0;
        uint32_t job_count = 0;
        uint32_t other_job_count = 0;
        for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
            for (uint32_t index = 0; index < counts[pass]; index += 1) {
                project_git_request_check(&app, project_of(directories[index]));
            }
            // The frame that starts the jobs, then one per job that finished.
            app_run_frame(&app, nullptr, 0);
            frame_count += 1;
            job_count += part_job_counts().check_count;
            other_job_count += part_job_counts().other_count;
            while (app.jobs.started_count > 0) {
                static PlatformEvent events[8];
                uint32_t event_count = platform_wait_events(events, 8, 0.05);
                app_run_frame(&app, events, event_count);
                frame_count += 1;
                other_job_count += part_job_counts().other_count;
            }
        }
        uint64_t wall_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
        uint64_t cpu_nanoseconds = thread_cpu_nanoseconds() - start_cpu_nanoseconds;
        CHECK(job_count == ROUND_COUNT * counts[pass] && other_job_count == 0);
        for (uint32_t index = 0; index < counts[pass]; index += 1) {
            CHECK(app.projects[project_of(directories[index])].git.base_generation == generations[index]);
        }
        printf(
            "  a look at %2u projects that finds nothing: %u jobs, %.1f frames, %.3f ms, %.3f ms of them on the main loop "
            "thread\n",
            counts[pass], job_count / ROUND_COUNT, (double)frame_count / ROUND_COUNT,
            (double)wall_nanoseconds / 1e6 / ROUND_COUNT, (double)cpu_nanoseconds / 1e6 / ROUND_COUNT);
        // Without the focus and without a change the part asks for nothing: no job, no frame.
        PlatformEvent event = {};
        event.kind = PlatformEventKind::WindowFocus;
        app_run_frame(&app, &event, 1);
        app_run_until_idle(&app);
        for (uint32_t frame = 0; frame < 300; frame += 1) {
            app_run_frame(&app, nullptr, 0);
            CHECK(part_job_counts().check_count + part_job_counts().other_count == 0);
        }
        app_run_until_idle(&app);
        CHECK(!app.is_work_outstanding && app.next_due_nanoseconds == UINT64_MAX);
        app_end();
    }
    end_test("cost_of_a_look");
}

int main() {
    project_git_tests_begin();
    test_commands_beside();
    test_rebase_of_twenty_commits();
    test_places_of_the_git_directory();
    test_index_lock();
    test_cost_of_a_look();
    project_git_tests_end();
    return test_finish("app_project_git_notices");
}
