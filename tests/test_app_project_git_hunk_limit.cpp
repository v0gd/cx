#include "test_app_project_git_model.h"

// A comparison that finds more hunks than a tab may have (DOCUMENT_DIFF_HUNK_LIMIT) is shown with
// a last hunk that holds every line below the others. The status line says so beside the counts
// for as long as that is what is shown, and a message says it once. The first test lowers the
// limit to 8 hunks (ProjectGit.diff_hunk_limit), so that files of forty lines reach it and every
// way in and out of the state is cheap; the second reaches the limit itself.

constexpr uint64_t HUNK_LIMIT = 8;
constexpr uint32_t LINE_COUNT = 40;
static const char ITEM[] = "coarse diff: too many hunks";

static void draw() {
    app.is_draw_needed = true;
    app_run_frame(&app, nullptr, 0);
    app_run_until_idle(&app);
}

// Numbered lines; every `changed_step`th one differs from the base when that is not 0.
static const char *numbered_lines(uint32_t changed_step) {
    static char text[LINE_COUNT * 32];
    uint64_t size = 0;
    for (uint32_t line = 0; line < LINE_COUNT; line += 1) {
        bool is_changed = changed_step != 0 && line % changed_step == 1;
        size += (uint64_t)snprintf(text + size, sizeof(text) - size, "%s line %u\n", is_changed ? "changed" : "base", line);
    }
    return text;
}

// The counts in the status line are those of the hunks of the tab, the last hunk included.
static bool counts_are_those_of_the_hunks(uint32_t tab_index) {
    const DocumentDiff *diff = &app.tabs[tab_index].diff;
    ProjectGitLineCounts expected = {};
    for (uint64_t index = 0; index < diff->hunks.count; index += 1) {
        const DiffHunk *hunk = &diff->hunks.items[index];
        uint64_t modified_count = minimum(hunk->base_line_count, hunk->document_line_count);
        expected.modified_count += modified_count;
        expected.added_count += hunk->document_line_count - modified_count;
        expected.removed_count += hunk->base_line_count - modified_count;
    }
    ProjectGitLineCounts shown = {};
    return status_line_counts(&shown) && memcmp(&shown, &expected, sizeof(shown)) == 0;
}

static void test_more_hunks_than_the_limit() {
    String directory = repository_create("limit", "");
    write_file(directory, "many.txt", numbered_lines(0));
    write_file(directory, "few.txt", numbered_lines(0));
    write_file(directory, "exact.txt", numbered_lines(0));
    commit_all(directory, "first");
    // 20 changed lines with a line of the base between them: 20 hunks. 8 of them: exactly the limit.
    write_file(directory, "many.txt", numbered_lines(2));
    write_file(directory, "few.txt", numbered_lines(10));
    write_file(directory, "exact.txt", numbered_lines(5));
    String base_text = string_from_c_string(numbered_lines(0));
    base_text = {(const uint8_t *)memcpy(arena_allocate(&git_arena, base_text.size, 1), base_text.data, base_text.size),
                 base_text.size};

    app_begin(1800, 400, 1.0f, &directory, 1);
    app.projects[project_of(directory)].git.diff_hunk_limit = HUNK_LIMIT;

    // Fewer hunks, and as many as the limit: nothing is coarse and nothing is said.
    uint32_t few_tab = open_file(directory, "few.txt");
    draw();
    CHECK(app.tabs[few_tab].diff.has_hunks && app.tabs[few_tab].diff.hunks.count == 4);
    CHECK(!app.tabs[few_tab].git.is_hunk_limit_reached && !status_has_item(ITEM) && message_is(""));
    uint32_t exact_tab = open_file(directory, "exact.txt");
    draw();
    CHECK(app.tabs[exact_tab].diff.has_hunks && app.tabs[exact_tab].diff.hunks.count == HUNK_LIMIT);
    CHECK(tab_hunks_are_exact(exact_tab, base_text));
    CHECK(!app.tabs[exact_tab].git.is_hunk_limit_reached && !status_has_item(ITEM) && message_is(""));

    // More: the hunks are those of the limit, the last one reaches to the end of both texts, the
    // counts are those of these hunks, and the status line says what it shows.
    uint32_t many_tab = open_file(directory, "many.txt");
    draw();
    const DocumentDiff *diff = &app.tabs[many_tab].diff;
    const Document *document = &app.documents[app.tabs[many_tab].document_index].document;
    CHECK(diff->has_hunks && diff->hunks.count == HUNK_LIMIT);
    if (diff->has_hunks && diff->hunks.count == HUNK_LIMIT) {
        const DiffHunk *last_hunk = &diff->hunks.items[HUNK_LIMIT - 1];
        CHECK(last_hunk->document_first_line + last_hunk->document_line_count == LINE_COUNT);
        CHECK(last_hunk->base_first_line + last_hunk->base_line_count == LINE_COUNT);
        CHECK(last_hunk->document_line_count > 20);
        uint64_t used_size = git_arena.used_size;
        CHECK(hunks_turn_into(diff->hunks.items, diff->hunks.count, base_text, document_bytes(document, &git_arena)));
        arena_rewind(&git_arena, used_size);
    }
    CHECK(app.tabs[many_tab].git.is_hunk_limit_reached && status_has_item(ITEM));
    CHECK(counts_are_those_of_the_hunks(many_tab));
    CHECK(message_is("many.txt: coarse diff, more than 8 hunks: the last hunk holds every line below the others"));

    // Said once: frames, and comparisons of the edited document that find the same, say no more.
    status_line_set_message(&app, MessageKind::Information, {});
    draw();
    CHECK(message_is("") && status_has_item(ITEM));
    uint64_t hunks_generation = diff->hunks_generation;
    CHECK(run("key Command+Down\ntext one more line\nkey Return\ntext and another\nwait"));
    draw();
    CHECK(diff->hunks_generation != hunks_generation && diff->hunks.count == HUNK_LIMIT);
    CHECK(app.tabs[many_tab].git.is_hunk_limit_reached && status_has_item(ITEM) && message_is(""));
    CHECK(counts_are_those_of_the_hunks(many_tab));

    // The other tabs show no such item, and coming back shows it again without a message.
    CHECK(run("key Control+Shift+Tab\nwait"));
    draw();
    CHECK(app_active_tab(&app) == exact_tab && !status_has_item(ITEM) && message_is(""));
    CHECK(run("key Control+Tab\nwait"));
    draw();
    CHECK(app_active_tab(&app) == many_tab && status_has_item(ITEM) && message_is(""));

    // With fewer differences the next comparison fits: the item goes. With many again it is said again.
    CHECK(run("key Command+A\nwait"));
    editing_insert_text(&app, string_from_c_string(numbered_lines(10)));
    CHECK(run("wait"));
    draw();
    CHECK(diff->has_hunks && diff->hunks.count == 4 && tab_hunks_are_exact(many_tab, base_text));
    CHECK(!app.tabs[many_tab].git.is_hunk_limit_reached && !status_has_item(ITEM) && message_is(""));
    CHECK(run("key Command+A\nwait"));
    editing_insert_text(&app, string_from_c_string(numbered_lines(2)));
    CHECK(run("wait"));
    draw();
    CHECK(diff->has_hunks && diff->hunks.count == HUNK_LIMIT);
    CHECK(app.tabs[many_tab].git.is_hunk_limit_reached && status_has_item(ITEM));
    CHECK(message_is("many.txt: coarse diff, more than 8 hunks: the last hunk holds every line below the others"));
    app_end();
    end_test("more_hunks_than_the_limit");
}

static const char MESSAGE[] = "ways.txt: coarse diff, more than 8 hunks: the last hunk holds every line below the others";

// The other ways out of the state and back into it: an edit that makes a hunk more (nothing new is
// said), another base, a file that changes on disk, and a file that is not at the base.
static void test_ways_out_of_the_state() {
    String directory = repository_create("ways", "");
    write_file(directory, "ways.txt", numbered_lines(0));
    commit_all(directory, "first");
    git(directory, "git checkout -q -b near");
    write_file(directory, "ways.txt", numbered_lines(4));
    commit_all(directory, "near");
    git(directory, "git checkout -q main");
    // 10 changed lines with three lines of the base between them: 10 hunks.
    write_file(directory, "ways.txt", numbered_lines(4));

    app_begin(1800, 400, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    app.projects[project_index].git.diff_hunk_limit = HUNK_LIMIT;
    uint32_t tab_index = open_file(directory, "ways.txt");
    draw();
    const DocumentDiff *diff = &app.tabs[tab_index].diff;
    const ProjectGitTab *tab_git = &app.tabs[tab_index].git;
    CHECK(diff->has_hunks && diff->hunks.count == HUNK_LIMIT && tab_git->is_hunk_limit_reached);
    CHECK(status_has_item(ITEM) && message_is(MESSAGE) && counts_are_those_of_the_hunks(tab_index));

    // Line 3 has lines of the base on both sides: changing it makes a hunk more, and the next
    // comparison finds the limit again.
    status_line_set_message(&app, MessageKind::Information, {});
    uint64_t hunks_generation = diff->hunks_generation;
    CHECK(run("key Down\nkey Down\nkey Down\ntext x\nwait"));
    draw();
    CHECK(diff->has_hunks && diff->hunks.count == HUNK_LIMIT && diff->hunks_generation != hunks_generation);
    CHECK(tab_git->is_hunk_limit_reached && status_has_item(ITEM) && message_is(""));
    CHECK(counts_are_those_of_the_hunks(tab_index));
    CHECK(run("key Command+Z\nwait"));
    draw();
    CHECK(tab_git->is_hunk_limit_reached && status_has_item(ITEM) && message_is(""));

    // Against the branch that holds the same text nothing differs; back at HEAD it is said again.
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::LocalBranch, "near"));
    draw();
    CHECK(diff->has_hunks && diff->hunks.count == 0 && !tab_git->is_hunk_limit_reached);
    CHECK(!status_has_item(ITEM) && message_is(""));
    CHECK(choose_base(project_index, ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""));
    draw();
    CHECK(diff->has_hunks && diff->hunks.count == HUNK_LIMIT && tab_git->is_hunk_limit_reached);
    CHECK(status_has_item(ITEM) && message_is(MESSAGE));

    // The file changes on disk to one with few differences, and back.
    status_line_set_message(&app, MessageKind::Information, {});
    write_file(directory, "ways.txt", numbered_lines(20));
    app_report_change(path_in(directory, "ways.txt"));
    CHECK(run("wait"));
    draw();
    CHECK(diff->has_hunks && diff->hunks.count == 2 && !tab_git->is_hunk_limit_reached && !status_has_item(ITEM));
    CHECK(counts_are_those_of_the_hunks(tab_index));
    status_line_set_message(&app, MessageKind::Information, {});
    write_file(directory, "ways.txt", numbered_lines(4));
    app_report_change(path_in(directory, "ways.txt"));
    CHECK(run("wait"));
    draw();
    CHECK(diff->has_hunks && diff->hunks.count == HUNK_LIMIT && tab_git->is_hunk_limit_reached);
    CHECK(status_has_item(ITEM) && message_is(MESSAGE));

    // A base without the file: every line is added, one hunk, nothing coarse.
    status_line_set_message(&app, MessageKind::Information, {});
    git(directory, "git branch empty $(git commit-tree -m empty $(git hash-object -w -t tree /dev/null))");
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::LocalBranch, "empty"));
    draw();
    CHECK(diff->base_kind == DiffBaseKind::Absent && diff->hunks.count == 1 && !tab_git->is_hunk_limit_reached);
    CHECK(!status_has_item(ITEM) && message_is(""));
    app_end();
    end_test("ways_out_of_the_state");
}

// The limit itself: every second of 2.2 million lines differs, 1.1 million hunks.
static void test_more_hunks_than_the_real_limit() {
    constexpr uint64_t REAL_LINE_COUNT = 2200000;
    String directory = repository_create("real", "");
    Arena arena = arena_create(REAL_LINE_COUNT * 12);
    for (uint32_t version = 0; version < 2; version += 1) {
        arena_rewind(&arena, 0);
        StringBuilder text = string_builder_create(REAL_LINE_COUNT * 12 - 64, &arena);
        for (uint64_t line = 0; line < REAL_LINE_COUNT; line += 1) {
            if (version == 1 && line % 2 == 1) string_builder_append_byte(&text, 'c');
            string_builder_append_uint64(&text, line);
            string_builder_append_byte(&text, '\n');
        }
        CHECK(!text.is_truncated && test_file_write(path_in(directory, "real.txt"), string_builder_string(&text)));
        if (version == 0) commit_all(directory, "first");
    }
    arena_destroy(&arena);
    uint64_t start_nanoseconds = time_now_nanoseconds();
    app_begin(1800, 400, 1.0f, &directory, 1);
    uint32_t tab_index = open_file(directory, "real.txt");
    draw();
    const DocumentDiff *diff = &app.tabs[tab_index].diff;
    CHECK(app.projects[project_of(directory)].git.diff_hunk_limit == DOCUMENT_DIFF_HUNK_LIMIT);
    CHECK(diff->has_hunks && diff->hunks.count == DOCUMENT_DIFF_HUNK_LIMIT);
    if (diff->has_hunks && diff->hunks.count == DOCUMENT_DIFF_HUNK_LIMIT) {
        const DiffHunk *last_hunk = &diff->hunks.items[diff->hunks.count - 1];
        CHECK(last_hunk->document_first_line + last_hunk->document_line_count == REAL_LINE_COUNT);
        CHECK(last_hunk->document_line_count > 100000 && last_hunk->base_line_count == last_hunk->document_line_count);
    }
    CHECK(app.tabs[tab_index].git.is_hunk_limit_reached && status_has_item(ITEM));
    CHECK(message_is("real.txt: coarse diff, more than 1048576 hunks: the last hunk holds every line below the others"));
    CHECK(counts_are_those_of_the_hunks(tab_index));
    printf("more than DOCUMENT_DIFF_HUNK_LIMIT hunks in %llu lines: opened, compared and counted in %.0f ms\n",
           (unsigned long long)REAL_LINE_COUNT, (double)(time_now_nanoseconds() - start_nanoseconds) / 1.0e6);
    app_end();
    end_test("more_hunks_than_the_real_limit");
}

int main() {
    project_git_tests_begin();
    test_more_hunks_than_the_limit();
    test_ways_out_of_the_state();
    test_more_hunks_than_the_real_limit();
    project_git_tests_end();
    return test_finish("app_project_git_hunk_limit");
}
