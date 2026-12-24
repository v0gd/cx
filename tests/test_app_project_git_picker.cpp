#include "test_app_project_git_fixture.h"

// The base picker against the refs the git program lists.

static const ProjectGitBasePicker *picker() {
    return &app.git_tables.base_picker;
}

static bool open_picker() {
    bool is_run = run("key Shift+Command+B\nwait");
    return is_run && picker()->is_open && app.focus == Focus::BasePicker && !picker()->is_listing;
}

static uint32_t head_row() {
    return picker()->leading_ref_count;
}

// The row of a ref, INVALID_INDEX when the picker does not list it.
static uint32_t row_of(GitRefKind kind, const char *name) {
    for (uint32_t index = 0; index < picker()->ref_count; index += 1) {
        const GitRef *ref = &picker()->refs[index];
        if (ref->kind != kind || !string_equals(ref->name, string_from_c_string(name))) continue;
        return index < head_row() ? index : index + 1;
    }
    return INVALID_INDEX;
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
        String row_name = row == head_row() ? string_literal("HEAD") : state->refs[row < head_row() ? row : row - 1].name;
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

struct ExpectedRow {
    bool is_head;
    GitRefKind kind;
    const char *name;
    const char *revision;
};

// The rows from the top: main and the remote branch of that name, HEAD, then every other ref in
// the order of the kinds.
static const ExpectedRow EXPECTED_ROWS[] = {
    {false, GitRefKind::LocalBranch, "main", "refs/heads/main"},
    {false, GitRefKind::RemoteBranch, "origin/main", "refs/remotes/origin/main"},
    {true, GitRefKind::LocalBranch, "HEAD", "HEAD"},
    {false, GitRefKind::LocalBranch, "Feature/Main-Menu", "refs/heads/Feature/Main-Menu"},
    {false, GitRefKind::LocalBranch, "topic", "refs/heads/topic"},
    {false, GitRefKind::RemoteBranch, "origin/release", "refs/remotes/origin/release"},
    {false, GitRefKind::Tag, "v1", "refs/tags/v1"},
    {false, GitRefKind::Tag, "v2", "refs/tags/v2"},
    {false, GitRefKind::Tag, "v3-topic", "refs/tags/v3-topic"},
};
constexpr uint32_t EXPECTED_ROW_COUNT = sizeof(EXPECTED_ROWS) / sizeof(EXPECTED_ROWS[0]);
constexpr uint32_t EXPECTED_REF_COUNT = EXPECTED_ROW_COUNT - 1;
constexpr uint32_t EXPECTED_HEAD_ROW = 2;

// Every ref of the repository is a row, main and its remote branch in front of HEAD and the
// others behind it, and choosing a row gives the commit git names for it: as tip, and as merge
// base with HEAD.
static void test_refs() {
    String directory = repository_with_refs("refs");
    app_begin(1400, 900, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, "notes.txt");
    // The fetch of git 2.54 also makes the remote's HEAD, which that of git 2.39 did not: a symbolic ref, and no row.
    String listed = git(directory, "git for-each-ref --format='%%(refname)' | grep -cv '^refs/remotes/[^/]*/HEAD$'");
    uint64_t listed_count = 0;
    CHECK(string_parse_uint64(string_trim(listed), &listed_count) && listed_count == EXPECTED_REF_COUNT);

    CHECK(open_picker() && picker()->ref_count == EXPECTED_REF_COUNT && picker()->matches.count == EXPECTED_ROW_COUNT);
    CHECK(head_row() == EXPECTED_HEAD_ROW && selected_row() == EXPECTED_HEAD_ROW);
    CHECK(picker()->ref_base_kind == ProjectGitBaseKind::MergeBase);
    // The rows stand one below the other in the order of their numbers.
    float last_row_y = 0.0f;
    for (uint32_t row = 0; row < EXPECTED_ROW_COUNT; row += 1) {
        float x = 0.0f;
        float y = 0.0f;
        CHECK(item_center(ui_id(string_literal("base picker row"), row), &x, &y));
        CHECK(row == 0 || y == last_row_y + app.ui.metrics.row_height);
        last_row_y = y;
        if (!EXPECTED_ROWS[row].is_head) CHECK(row_of(EXPECTED_ROWS[row].kind, EXPECTED_ROWS[row].name) == row);
    }
    save_frame("project_git_picker");
    CHECK(run("key Escape\nwait") && !picker()->is_open && app.focus == Focus::EditorArea);
    CHECK(base_commit_is(project_index, directory, "HEAD"));

    for (uint32_t row = 0; row < EXPECTED_ROW_COUNT; row += 1) {
        const ExpectedRow *expected = &EXPECTED_ROWS[row];
        for (uint32_t pass = 0; pass < 2; pass += 1) {
            CHECK(open_picker());
            press_item(ui_id(string_literal("base picker kind"), pass), PointerButton::Left);
            press_item(ui_id(string_literal("base picker row"), row), PointerButton::Left);
            CHECK(!picker()->is_open && app.focus == Focus::EditorArea);
            const ProjectGitBaseChoice *choice = &app.projects[project_index].git.base_choice;
            if (expected->is_head) {
                CHECK(choice->kind == ProjectGitBaseKind::Head && base_commit_is(project_index, directory, "HEAD"));
                CHECK(tab_hunks_equal_git_diff(tab_index, directory, "HEAD", "notes.txt"));
                // The row of the choice in effect is the selected one when the popup opens.
                CHECK(open_picker() && selected_row() == row);
                CHECK(run("key Escape\nwait") && !picker()->is_open);
                continue;
            }
            CHECK(choice->kind == (pass == 0 ? ProjectGitBaseKind::MergeBase : ProjectGitBaseKind::RefTip));
            CHECK(choice->ref_kind == expected->kind &&
                  string_equals({choice->ref_name, choice->ref_name_size}, string_from_c_string(expected->name)));
            CHECK(open_picker() && selected_row() == row);
            CHECK(run("key Escape\nwait") && !picker()->is_open);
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
    // HEAD again, with Return: two rows below the first.
    CHECK(run("key Home\nkey Down\nkey Down\nkey Return\nwait") && !picker()->is_open);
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
    CHECK(selected_row() == EXPECTED_HEAD_ROW);
    CHECK(run("key Up\nkey Up\nwait") && selected_row() == 0);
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
    CHECK(matches_are("ma") && picker()->matches.count == 3 && selected_row() == row_of(GitRefKind::LocalBranch, "main"));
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
    CHECK(matches_are("head") && picker()->matches.count == 1 && selected_row() == EXPECTED_HEAD_ROW);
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

    CHECK(open_picker() && row_of(GitRefKind::LocalBranch, "topic") != INVALID_INDEX);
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
    CHECK(open_picker() && row_of(GitRefKind::LocalBranch, "topic") == INVALID_INDEX);
    CHECK(picker()->ref_count == EXPECTED_REF_COUNT - 1);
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

// The model of the order: a second list that takes the leading refs as they come, until the limit,
// and then every ref it did not take.
static bool model_ref_is_leading(const GitRef *ref) {
    char name[64];
    snprintf(name, sizeof(name), "%.*s", (int)ref->name.size, (const char *)ref->name.data);
    const char *branch = name;
    if (ref->kind == GitRefKind::RemoteBranch) {
        branch = strchr(name, '/');
        if (branch == nullptr) return false;
        branch += 1;
    } else if (ref->kind != GitRefKind::LocalBranch) {
        return false;
    }
    return strcmp(branch, "main") == 0 || strcmp(branch, "master") == 0;
}

static void test_order_against_model() {
    static const char *const NAMES[] = {"main",
                                        "master",
                                        "Main",
                                        "mainline",
                                        "master2",
                                        "topic",
                                        "feature/main",
                                        "main/feature",
                                        "origin/main",
                                        "origin/master",
                                        "origin/topic",
                                        "upstream/main",
                                        "fork/master",
                                        "origin/feature/main",
                                        "a/b/master",
                                        "origin/main/x",
                                        "v1",
                                        "origin",
                                        "/",
                                        "x/"};
    constexpr uint32_t NAME_COUNT = sizeof(NAMES) / sizeof(NAMES[0]);
    constexpr uint32_t REF_LIMIT = 96;
    static char numbered_names[REF_LIMIT][16];
    GitRef refs[REF_LIMIT];
    GitRef expected[REF_LIMIT];
    uint64_t seed = 20261224;
    uint32_t limited_round_count = 0;
    uint32_t leading_round_count = 0;
    for (uint32_t round = 0; round < 4000; round += 1) {
        // Every fourth round is a long list, and every second of those is rich in remote branches
        // named main and master: more of them than may lead.
        bool is_long = round % 4 == 1;
        bool is_rich = round % 8 == 1;
        uint32_t ref_count = (uint32_t)(random_next(&seed) % (is_long ? REF_LIMIT + 1 : 12));
        for (uint32_t index = 0; index < ref_count; index += 1) {
            GitRef *ref = &refs[index];
            *ref = {};
            ref->kind = (GitRefKind)(random_next(&seed) % 3);
            if (is_rich && random_next(&seed) % 2 == 0) {
                // A tag or a local branch of such a name now and then, which does not lead.
                if (random_next(&seed) % 8 != 0) ref->kind = GitRefKind::RemoteBranch;
                snprintf(numbered_names[index], sizeof(numbered_names[index]), "r%02u/%s",
                         (uint32_t)(random_next(&seed) % 40), random_next(&seed) % 2 == 0 ? "main" : "master");
                ref->name = string_from_c_string(numbered_names[index]);
            } else {
                ref->name = string_from_c_string(NAMES[random_next(&seed) % NAME_COUNT]);
            }
            // Which ref of the list it was.
            ref->commit_id.bytes[0] = (uint8_t)index;
            ref->commit_id.bytes[1] = (uint8_t)round;
        }
        uint32_t expected_count = 0;
        bool is_taken[REF_LIMIT] = {};
        for (uint32_t index = 0; index < ref_count && expected_count < PROJECT_GIT_PICKER_LEADING_REF_LIMIT; index += 1) {
            if (!model_ref_is_leading(&refs[index])) continue;
            expected[expected_count] = refs[index];
            expected_count += 1;
            is_taken[index] = true;
        }
        uint32_t expected_leading_count = expected_count;
        uint32_t leading_named_count = 0;
        for (uint32_t index = 0; index < ref_count; index += 1) {
            leading_named_count += model_ref_is_leading(&refs[index]) ? 1 : 0;
            if (is_taken[index]) continue;
            expected[expected_count] = refs[index];
            expected_count += 1;
        }
        limited_round_count += leading_named_count > PROJECT_GIT_PICKER_LEADING_REF_LIMIT ? 1 : 0;
        leading_round_count += expected_leading_count > 0 ? 1 : 0;

        uint32_t leading_count = project_git_picker_order_refs(refs, ref_count);
        bool is_equal = leading_count == expected_leading_count && expected_count == ref_count;
        for (uint32_t index = 0; index < ref_count && is_equal; index += 1) {
            is_equal = refs[index].kind == expected[index].kind && refs[index].name.data == expected[index].name.data &&
                       refs[index].name.size == expected[index].name.size &&
                       git_object_id_equals(refs[index].commit_id, expected[index].commit_id);
        }
        CHECK(is_equal);
        if (!is_equal) {
            fprintf(stderr, "round %u: %u refs, %u lead, the model has %u\n", round, ref_count, leading_count,
                    expected_leading_count);
            break;
        }
    }
    CHECK(limited_round_count > 100 && leading_round_count > 1000);
    CHECK(project_git_picker_order_refs(nullptr, 0) == 0);
}

// The rows of the open popup, from the top, are what grep makes of git's list: the branches main
// and master and the remote branches of those names, sixteen of them at most, then HEAD, then
// every other ref.
static bool rows_equal_git_list(String directory) {
    String expected = git(directory,
                          "git for-each-ref --format='%%(refname)' refs/heads refs/remotes refs/tags | "
                          "grep -v '^refs/remotes/[^/]*/HEAD$' > ../all-refs; "
                          "grep -E '^refs/heads/(main|master)$|^refs/remotes/[^/]+/(main|master)$' ../all-refs | "
                          "head -n %u > ../leading-refs; "
                          "cat ../leading-refs; echo HEAD; grep -v -x -F -f ../leading-refs ../all-refs; true",
                          PROJECT_GIT_PICKER_LEADING_REF_LIMIT);
    const ProjectGitBasePicker *state = picker();
    uint64_t offset = 0;
    uint32_t row = 0;
    bool is_equal = true;
    while (offset < expected.size && is_equal) {
        uint64_t end_offset = string_find_byte(expected, '\n', offset);
        if (end_offset == INVALID_OFFSET) end_offset = expected.size;
        String line = string_slice(expected, offset, end_offset);
        offset = end_offset + 1;
        if (string_equals(line, string_literal("HEAD"))) {
            is_equal = row == head_row();
        } else {
            GitRefKind kind = GitRefKind::Tag;
            String prefix = string_literal("refs/tags/");
            if (string_starts_with(line, string_literal("refs/heads/"))) {
                kind = GitRefKind::LocalBranch;
                prefix = string_literal("refs/heads/");
            } else if (string_starts_with(line, string_literal("refs/remotes/"))) {
                kind = GitRefKind::RemoteBranch;
                prefix = string_literal("refs/remotes/");
            }
            uint32_t ref_index = row < head_row() ? row : row - 1;
            is_equal = row != head_row() && ref_index < state->ref_count && state->refs[ref_index].kind == kind &&
                       string_equals(state->refs[ref_index].name, string_slice(line, prefix.size, line.size));
        }
        if (!is_equal) fprintf(stderr, "row %u is not %.*s\n", row, (int)line.size, (const char *)line.data);
        row += 1;
    }
    return is_equal && row == state->ref_count + 1;
}

// main, master and the remote branches of those names stand in front of HEAD, whatever else the
// repository has, and no more of them than the limit; the rows keep their numbers for the filter,
// the keys and a press.
static void test_leading_refs() {
    String directory = repository_with_refs("leading");
    git(directory, "git branch master v1 && git branch mainline v1 && git tag main v1 && git tag master-plan v1");
    git(directory, "git update-ref refs/remotes/origin/master HEAD~1 && git update-ref refs/remotes/upstream/main HEAD");
    git(directory, "git update-ref refs/remotes/fork/team/main HEAD && git update-ref refs/remotes/main/topic HEAD");
    app_begin(1400, 900, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    const ProjectGitBaseChoice *choice = &app.projects[project_index].git.base_choice;
    CHECK(open_picker() && rows_equal_git_list(directory));
    CHECK(head_row() == 5 && selected_row() == 5);
    CHECK(row_of(GitRefKind::LocalBranch, "main") == 0 && row_of(GitRefKind::LocalBranch, "master") == 1);
    CHECK(row_of(GitRefKind::RemoteBranch, "origin/main") == 2 && row_of(GitRefKind::RemoteBranch, "origin/master") == 3);
    CHECK(row_of(GitRefKind::RemoteBranch, "upstream/main") == 4);
    // What only looks like them stays where its kind and name put it.
    CHECK(row_of(GitRefKind::LocalBranch, "Feature/Main-Menu") == 6 && row_of(GitRefKind::LocalBranch, "mainline") == 7);
    CHECK(row_of(GitRefKind::RemoteBranch, "fork/team/main") == 9 && row_of(GitRefKind::RemoteBranch, "main/topic") == 10);
    CHECK(row_of(GitRefKind::Tag, "main") == 12 && row_of(GitRefKind::Tag, "master-plan") == 13);
    save_frame("project_git_picker_leading");

    // Home and Return: main, the first row.
    CHECK(run("key Home\nkey Return\nwait") && !picker()->is_open);
    CHECK(choice->kind == ProjectGitBaseKind::MergeBase && choice->ref_kind == GitRefKind::LocalBranch &&
          string_equals({choice->ref_name, choice->ref_name_size}, string_literal("main")));
    CHECK(base_commit_is(project_index, directory, "refs/heads/main"));
    // The filter keeps the order of the rows, and the first of them is the selected one.
    CHECK(open_picker() && selected_row() == 0);
    type_text("master");
    CHECK(matches_are("master") && picker()->matches.count == 3 && selected_row() == 1);
    CHECK(picker()->matches.items[1] == 3 && picker()->matches.items[2] == 13);
    press_item(ui_id(string_literal("base picker kind"), 1), PointerButton::Left);
    press_item(ui_id(string_literal("base picker row"), 3), PointerButton::Left);
    CHECK(!picker()->is_open && choice->kind == ProjectGitBaseKind::RefTip && choice->ref_kind == GitRefKind::RemoteBranch &&
          string_equals({choice->ref_name, choice->ref_name_size}, string_literal("origin/master")));
    CHECK(base_commit_is(project_index, directory, "refs/remotes/origin/master"));
    CHECK(open_picker() && selected_row() == 3);
    // The tag named main is a row of its own, behind HEAD.
    press_item(ui_id(string_literal("base picker row"), 12), PointerButton::Left);
    CHECK(!picker()->is_open && choice->ref_kind == GitRefKind::Tag &&
          string_equals({choice->ref_name, choice->ref_name_size}, string_literal("main")));
    CHECK(base_commit_is(project_index, directory, "refs/tags/main"));

    // Twenty more remotes with both branches: sixteen refs lead, and the others keep their places.
    git(directory, "for i in $(seq 10 29); do echo \"create refs/remotes/r$i/main $(git rev-parse HEAD)\"; "
                   "echo \"create refs/remotes/r$i/master $(git rev-parse HEAD~1)\"; done | git update-ref --stdin");
    CHECK(open_picker() && rows_equal_git_list(directory));
    CHECK(head_row() == PROJECT_GIT_PICKER_LEADING_REF_LIMIT && picker()->ref_count == 16 + 40);
    CHECK(row_of(GitRefKind::RemoteBranch, "r15/master") == 15 && row_of(GitRefKind::RemoteBranch, "r16/main") == 23);
    CHECK(row_of(GitRefKind::RemoteBranch, "upstream/main") == 51 && selected_row() == row_of(GitRefKind::Tag, "main"));
    save_frame("project_git_picker_leading_limit");
    CHECK(run("key Escape\nwait") && !picker()->is_open);

    // No main and no master: HEAD is the first row, as it is in a repository without refs.
    git(directory, "git checkout -q --detach && git branch -q -D main master && "
                   "git for-each-ref --format='delete %%(refname)' refs/remotes | git update-ref --no-deref --stdin");
    CHECK(open_picker() && rows_equal_git_list(directory) && head_row() == 0);
    CHECK(row_of(GitRefKind::Tag, "main") == 4 && selected_row() == 4);
    CHECK(run("key Home\nkey Return\nwait") && !picker()->is_open && choice->kind == ProjectGitBaseKind::Head);
    app_end();
}

int main() {
    project_git_tests_begin();

    test_order_against_model();
    test_refs();
    end_test("refs");
    test_leading_refs();
    end_test("leading_refs");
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
