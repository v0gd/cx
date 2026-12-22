#include "test_app_project_git_fixture.h"

// The base picker against the refs the git program lists.

static const ProjectGitBasePicker *picker() {
    return &app.git_tables.base_picker;
}

static bool open_picker() {
    bool is_run = run("key Shift+Command+B\nwait");
    return is_run && picker()->is_open && app.focus == Focus::BasePicker && !picker()->is_listing;
}

// The row of a ref, 0 when the picker does not list it.
static uint32_t row_of(GitRefKind kind, const char *name) {
    for (uint32_t index = 0; index < picker()->ref_count; index += 1) {
        const GitRef *ref = &picker()->refs[index];
        if (ref->kind == kind && string_equals(ref->name, string_from_c_string(name))) return index + 1;
    }
    return 0;
}

static uint32_t selected_row() {
    const ProjectGitBasePicker *state = picker();
    return state->selected_match_index < state->matches.count ? (uint32_t)state->matches.items[state->selected_match_index]
                                                              : INVALID_INDEX;
}

static void type_text(const char *text) {
    char script[512];
    snprintf(script, sizeof(script), "text %s\nwait", text);
    CHECK(run(script));
}

// Every row whose name contains `text`, by strcasestr.
static bool matches_are(const char *text) {
    const ProjectGitBasePicker *state = picker();
    uint64_t match_index = 0;
    bool is_equal = true;
    for (uint32_t row = 0; row <= state->ref_count && is_equal; row += 1) {
        char name[2048];
        String row_name = row == 0 ? string_literal("HEAD") : state->refs[row - 1].name;
        snprintf(name, sizeof(name), "%.*s", (int)row_name.size, (const char *)row_name.data);
        if (strcasestr(name, text) == nullptr) continue;
        is_equal = match_index < state->matches.count && state->matches.items[match_index] == row;
        match_index += 1;
    }
    return is_equal && match_index == state->matches.count && state->filter_next_row == state->ref_count + 1;
}

static String repository_with_refs(const char *name) {
    char origin_name[128];
    snprintf(origin_name, sizeof(origin_name), "origin-of-%s", name);
    String origin = repository_create(origin_name, "");
    write_file(origin, "notes.txt", "one\ntwo\nthree\n");
    commit_all(origin, "first");
    git(origin, "git checkout -q -b release");
    write_file(origin, "notes.txt", "one\ntwo\nthree\nreleased\n");
    commit_all(origin, "release");

    String directory = repository_create(name, "");
    git(directory, "git remote add origin ../%s && git fetch -q origin", origin_name);
    git(directory, "git merge -q --ff-only origin/main && git tag v1");
    write_file(directory, "notes.txt", "one\nTWO\nthree\n");
    commit_all(directory, "second");
    git(directory, "git tag -a v2 -m 'an annotated tag' && git branch topic && git branch Feature/Main-Menu v1");
    git(directory, "git checkout -q topic");
    write_file(directory, "notes.txt", "zero\none\nTWO\nthree\n");
    commit_all(directory, "on topic");
    git(directory, "git tag -a v3-topic -m 'another annotated tag' && git checkout -q main");
    write_file(directory, "notes.txt", "one\nTWO\nthree\nfour\n");
    commit_all(directory, "third");
    write_file(directory, "notes.txt", "one\nTWO\nthree\nfour\nfive, not committed\n");
    return directory;
}

struct ExpectedRef {
    GitRefKind kind;
    const char *name;
    const char *revision;
};

static const ExpectedRef EXPECTED_REFS[] = {
    {GitRefKind::LocalBranch, "Feature/Main-Menu", "refs/heads/Feature/Main-Menu"},
    {GitRefKind::LocalBranch, "main", "refs/heads/main"},
    {GitRefKind::LocalBranch, "topic", "refs/heads/topic"},
    {GitRefKind::RemoteBranch, "origin/main", "refs/remotes/origin/main"},
    {GitRefKind::RemoteBranch, "origin/release", "refs/remotes/origin/release"},
    {GitRefKind::Tag, "v1", "refs/tags/v1"},
    {GitRefKind::Tag, "v2", "refs/tags/v2"},
    {GitRefKind::Tag, "v3-topic", "refs/tags/v3-topic"},
};
constexpr uint32_t EXPECTED_REF_COUNT = sizeof(EXPECTED_REFS) / sizeof(EXPECTED_REFS[0]);

// Every ref of the repository is a row, in the order of the kinds, and choosing it gives the
// commit git names for it: as tip, and as merge base with HEAD.
static void test_refs() {
    String directory = repository_with_refs("refs");
    app_begin(1400, 900, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, "notes.txt");
    // The fetch of git 2.54 also makes the remote's HEAD, which that of git 2.39 did not: a symbolic ref, and no row.
    String listed = git(directory, "git for-each-ref --format='%%(refname)' | grep -cv '^refs/remotes/[^/]*/HEAD$'");
    uint64_t listed_count = 0;
    CHECK(string_parse_uint64(string_trim(listed), &listed_count) && listed_count == EXPECTED_REF_COUNT);

    CHECK(open_picker() && picker()->ref_count == EXPECTED_REF_COUNT && picker()->matches.count == EXPECTED_REF_COUNT + 1);
    CHECK(selected_row() == 0 && picker()->ref_base_kind == ProjectGitBaseKind::MergeBase);
    for (uint32_t index = 0; index < EXPECTED_REF_COUNT; index += 1) {
        CHECK(row_of(EXPECTED_REFS[index].kind, EXPECTED_REFS[index].name) == index + 1);
    }
    save_frame("project_git_picker");
    CHECK(run("key Escape\nwait") && !picker()->is_open && app.focus == Focus::EditorArea);
    CHECK(base_commit_is(project_index, directory, "HEAD"));

    for (uint32_t index = 0; index < EXPECTED_REF_COUNT; index += 1) {
        const ExpectedRef *expected = &EXPECTED_REFS[index];
        for (uint32_t pass = 0; pass < 2; pass += 1) {
            CHECK(open_picker());
            uint32_t row = row_of(expected->kind, expected->name);
            press_item(ui_id(string_literal("base picker kind"), pass), PointerButton::Left);
            press_item(ui_id(string_literal("base picker row"), row), PointerButton::Left);
            CHECK(!picker()->is_open && app.focus == Focus::EditorArea);
            const ProjectGitBaseChoice *choice = &app.projects[project_index].git.base_choice;
            CHECK(choice->kind == (pass == 0 ? ProjectGitBaseKind::MergeBase : ProjectGitBaseKind::RefTip));
            CHECK(choice->ref_kind == expected->kind &&
                  string_equals({choice->ref_name, choice->ref_name_size}, string_from_c_string(expected->name)));
            char revision[256];
            if (pass == 0) {
                String merge_base = git(directory, "git merge-base HEAD '%s'", expected->revision);
                snprintf(revision, sizeof(revision), "%.*s", (int)merge_base.size, (const char *)merge_base.data);
            } else {
                snprintf(revision, sizeof(revision), "%s", expected->revision);
            }
            CHECK(base_commit_is(project_index, directory, revision));
            // The hunks of the open tab are against the chosen base.
            CHECK(tab_hunks_equal_git_diff(tab_index, directory, revision, "notes.txt"));
        }
    }

    // The choice in effect is the selected row when the popup opens, and "tip" stays chosen.
    CHECK(open_picker() && selected_row() == row_of(GitRefKind::Tag, "v3-topic"));
    CHECK(picker()->ref_base_kind == ProjectGitBaseKind::RefTip);
    // HEAD again, with Return.
    CHECK(run("key Home\nkey Return\nwait") && !picker()->is_open);
    CHECK(app.projects[project_index].git.base_choice.kind == ProjectGitBaseKind::Head);
    CHECK(base_commit_is(project_index, directory, "HEAD") &&
          tab_hunks_equal_git_diff(tab_index, directory, "HEAD", "notes.txt"));
    app_end();
    CHECK(used_repository_count() == 0 && picker()->arena.memory == nullptr);
}

// The text of the field filters, and every key does what the header says.
static void test_filter_and_keys() {
    String directory = repository_with_refs("keys");
    git(directory, "for i in $(seq 100 139); do git tag build-$i v1; done");
    app_begin(1400, 900, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t row_count = EXPECTED_REF_COUNT + 40 + 1;
    CHECK(open_picker() && picker()->matches.count == row_count && matches_are(""));
    save_frame("project_git_picker_long_list");

    // Up, Down, the page keys, Home and End; the selected row stays in view.
    const UiMetrics *metrics = &app.ui.metrics;
    CHECK(run("key Up\nwait") && selected_row() == 0);
    CHECK(run("key Down\nkey Down\nwait") && selected_row() == 2);
    CHECK(run("key PageDown\nwait") && selected_row() == 2 + PROJECT_GIT_PICKER_LIST_ROW_COUNT - 1);
    CHECK(picker()->scroll_y > 0.0);
    CHECK(run("key PageUp\nwait") && selected_row() == 2);
    CHECK(run("key End\nwait") && selected_row() == row_count - 1);
    double last_row_y = (double)(row_count - 1) * (double)metrics->row_height;
    CHECK(picker()->scroll_y > 0.0 && picker()->scroll_y <= last_row_y);
    CHECK(run("key Down\nkey PageDown\nwait") && selected_row() == row_count - 1);
    CHECK(run("key Home\nwait") && selected_row() == 0 && picker()->scroll_y == 0.0);
    CHECK(run("key Command+Down\nwait") && selected_row() == row_count - 1);
    CHECK(run("key Command+Up\nwait") && selected_row() == 0 && picker()->scroll_y == 0.0);
    CHECK(run("key PageUp\nwait") && selected_row() == 0);

    // A part of a name, ASCII letters without case.
    type_text("MA");
    CHECK(matches_are("ma") && picker()->matches.count == 3 &&
          selected_row() == row_of(GitRefKind::LocalBranch, "Feature/Main-Menu"));
    save_frame("project_git_picker_filtered");
    type_text("in-");
    CHECK(matches_are("main-") && picker()->matches.count == 1);
    CHECK(run("key Backspace\nkey Backspace\nkey Backspace\nwait") && matches_are("ma"));
    type_text("zzz");
    CHECK(matches_are("mazzz") && picker()->matches.count == 0);
    // Nothing to choose: Return changes nothing.
    CHECK(run("key Return\nwait") && picker()->is_open);
    CHECK(app.projects[project_index].git.base_choice.kind == ProjectGitBaseKind::Head);
    CHECK(run("key Command+A\nwait"));
    type_text("head");
    CHECK(matches_are("head") && picker()->matches.count == 1 && selected_row() == 0);
    CHECK(run("key Command+A\nwait"));
    type_text("build-12");
    CHECK(matches_are("build-12") && picker()->matches.count == 10);
    // Left and Right belong to the field, and so do pasted and cut text.
    CHECK(run("key Left\nkey Backspace\nwait") && matches_are("build-2"));
    CHECK(run("key Command+A\nkey Command+X\nwait") && matches_are("") && picker()->matches.count == row_count);
    CHECK(run("key Command+V\nwait") && matches_are("build-2"));
    CHECK(run("key Command+A\nkey Command+C\nkey Right\nkey Command+V\nwait") && matches_are("build-2build-2"));

    // Tab and the two buttons say what a ref gives; Down and Return choose.
    CHECK(run("key Command+A\nwait"));
    type_text("topic");
    CHECK(picker()->matches.count == 2 && selected_row() == row_of(GitRefKind::LocalBranch, "topic"));
    CHECK(run("key Tab\nwait") && picker()->ref_base_kind == ProjectGitBaseKind::RefTip);
    CHECK(run("key Tab\nwait") && picker()->ref_base_kind == ProjectGitBaseKind::MergeBase);
    press_item(ui_id(string_literal("base picker kind"), 1), PointerButton::Left);
    CHECK(picker()->is_open && picker()->ref_base_kind == ProjectGitBaseKind::RefTip);
    press_item(ui_id(string_literal("base picker kind"), 0), PointerButton::Left);
    CHECK(picker()->is_open && picker()->ref_base_kind == ProjectGitBaseKind::MergeBase);
    CHECK(run("key Down\nkey Return\nwait") && !picker()->is_open);
    const ProjectGitBaseChoice *choice = &app.projects[project_index].git.base_choice;
    CHECK(choice->kind == ProjectGitBaseKind::MergeBase && choice->ref_kind == GitRefKind::Tag &&
          string_equals({choice->ref_name, choice->ref_name_size}, string_literal("v3-topic")));
    String merge_base = git(directory, "git merge-base HEAD v3-topic");
    char revision[128];
    snprintf(revision, sizeof(revision), "%.*s", (int)merge_base.size, (const char *)merge_base.data);
    CHECK(base_commit_is(project_index, directory, revision));

    // Escape and a press outside the popup change nothing. The item of the status line opens it.
    press_item(ui_id(string_literal("status item"), 1), PointerButton::Left);
    CHECK(picker()->is_open && app.focus == Focus::BasePicker && selected_row() == row_of(GitRefKind::Tag, "v3-topic"));
    CHECK(ui_text_field_text(&picker()->field).size == 0);
    type_text("main");
    CHECK(run("key Escape\nwait") && !picker()->is_open && app.focus == Focus::EditorArea);
    CHECK(run("key Shift+Command+B\nwait") && picker()->is_open);
    send(PlatformEventKind::PointerMove, 4.0f, 300.0f, PointerButton::Left);
    send(PlatformEventKind::PointerPress, 4.0f, 300.0f, PointerButton::Left);
    send(PlatformEventKind::PointerRelease, 4.0f, 300.0f, PointerButton::Left);
    app_run_until_idle(&app);
    CHECK(!picker()->is_open && choice->kind == ProjectGitBaseKind::MergeBase && choice->ref_kind == GitRefKind::Tag);
    // Keys that are not the popup's do nothing underneath it.
    uint32_t tab_count = app.projects[project_index].tab_count;
    CHECK(run("key Shift+Command+B\nkey Command+N\nkey F7\nwait") && picker()->is_open);
    CHECK(app.projects[project_index].tab_count == tab_count);
    app_end();
}

// No repository: a message and no popup. A project that is closed takes its popup with it.
static void test_without_repository() {
    String plain = test_path(&files, "plain-directory");
    CHECK(mkdir(test_c_string(plain), 0755) == 0);
    write_file(plain, "notes.txt", "notes\n");
    String directory = repository_with_refs("closed");
    String paths[2] = {plain, directory};
    app_begin(1400, 900, 2.0f, paths, 2);
    project_select(&app, project_of(plain));
    CHECK(run("key Shift+Command+B\nwait") && !picker()->is_open && app.focus != Focus::BasePicker);
    CHECK(message_is("plain-directory: no base to choose: the project is in no git repository"));

    project_select(&app, project_of(directory));
    // Closed while the refs are listed, and while the popup shows them.
    CHECK(run("key Shift+Command+B") && picker()->is_open);
    project_close(&app, project_of(directory));
    app_run_until_idle(&app);
    CHECK(!picker()->is_open && picker()->arena.memory == nullptr && !picker()->is_listing && used_repository_count() == 0);
    CHECK(app.focus != Focus::BasePicker);
    app_end();

    app_begin(1400, 900, 2.0f, &directory, 1);
    CHECK(open_picker() && picker()->ref_count == EXPECTED_REF_COUNT);
    app_end();
    CHECK(used_repository_count() == 0 && picker()->arena.memory == nullptr);
}

// A ref that is removed while the popup lists it can still be chosen: the project then has no
// base, says why, and never keeps the base it had. When the ref is back, so is the base.
static void test_ref_gone_while_open() {
    String directory = repository_with_refs("gone");
    app_begin(1400, 900, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, "notes.txt");
    const ProjectGit *project_git = &app.projects[project_index].git;
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab->diff.base_kind == DiffBaseKind::Present && base_commit_is(project_index, directory, "HEAD"));
    String topic_commit = git(directory, "git rev-parse topic");
    char topic_revision[128];
    snprintf(topic_revision, sizeof(topic_revision), "%.*s", (int)topic_commit.size, (const char *)topic_commit.data);

    CHECK(open_picker() && row_of(GitRefKind::LocalBranch, "topic") != 0);
    git(directory, "git branch -q -D topic");
    type_text("topic");
    CHECK(selected_row() == row_of(GitRefKind::LocalBranch, "topic"));
    CHECK(run("key Tab\nkey Return\nwait") && !picker()->is_open);
    CHECK(project_git->base_choice.kind == ProjectGitBaseKind::RefTip &&
          project_git->base_state == ProjectGitBaseState::Failed);
    CHECK(project_git->problem == ProjectGitProblem::RefGone && used_base_count() == 0 && used_diff_base_count() == 0);
    CHECK(tab->diff.base_kind == DiffBaseKind::None && !tab->diff.has_hunks);
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    CHECK(status_has_item("no diff: the base ref is gone") && status_item_starting_with("+") == nullptr);

    // The popup opened again does not list it; made again, the ref is the base.
    CHECK(open_picker() && row_of(GitRefKind::LocalBranch, "topic") == 0 && picker()->ref_count == EXPECTED_REF_COUNT - 1);
    CHECK(run("key Escape\nwait") && !picker()->is_open);
    git(directory, "git branch -q topic '%s'", topic_revision);
    notice();
    CHECK(base_commit_is(project_index, directory, topic_revision) &&
          base_files_are(project_index, directory, topic_revision));
    CHECK(tab_matches_base(tab_index, directory, topic_revision, "notes.txt"));
    app_end();
}

// A popup that is closed while its refs are listed keeps none of them.
static void test_closed_while_listing() {
    String directory = repository_with_refs("listing");
    app_begin(1400, 900, 2.0f, &directory, 1);
    CHECK(run("key Shift+Command+B") && picker()->is_open);
    for (uint32_t frame = 0; frame < 1000 && !picker()->is_listing; frame += 1) app_run_frame(&app, nullptr, 0);
    CHECK(picker()->is_listing);
    // The job has made its list, which is not taken yet.
    while (job_queue_unfinished_count(&app.jobs.queue) > 0) usleep(500);
    CHECK(picker()->arena.used_size > 0);
    // The frame that closes the popup takes the job after the key.
    CHECK(run("key Escape\nwait") && !picker()->is_open && !picker()->is_listing);
    CHECK(picker()->refs == nullptr && picker()->arena.used_size == 0);
    // And lists them again when it is opened.
    CHECK(open_picker() && picker()->ref_count == EXPECTED_REF_COUNT);
    app_end();
}

int main() {
    project_git_tests_begin();

    test_refs();
    end_test("refs");
    test_filter_and_keys();
    end_test("filter_and_keys");
    test_without_repository();
    end_test("without_repository");
    test_ref_gone_while_open();
    end_test("ref_gone_while_open");
    test_closed_while_listing();
    end_test("closed_while_listing");

    project_git_tests_end();
    return test_finish("app_project_git_picker");
}
