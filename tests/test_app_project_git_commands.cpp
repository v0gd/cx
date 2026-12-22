#include "test_app_project_git_fixture.h"

// The hunk commands against the hunks `git diff -U0` prints, the ghost rows of a tab, and the
// base choice as text.

constexpr uint32_t TARGET_LIMIT = 4096;
static uint64_t target_lines[TARGET_LIMIT];
static uint32_t target_count;

// The line of every hunk of `git diff -U0 HEAD -- <path>`: for "@@ -a,b +c,d @@" the line c - 1,
// and for d == 0 the line behind line c, which is the line c in lines counted from 0.
static void read_target_lines(String directory, const char *path, uint64_t line_count) {
    char command[512];
    snprintf(command, sizeof(command), "git diff --no-color --no-ext-diff -U0 HEAD -- '%s' | grep -o '^@@ [^@]*@@' || true",
             path);
    String output = git_bytes(directory, command, 1 << 20);
    target_count = 0;
    uint64_t offset = 0;
    while (offset < output.size) {
        uint64_t end_offset = string_find_byte(output, '\n', offset);
        if (end_offset == INVALID_OFFSET) end_offset = output.size;
        uint64_t plus_offset = string_find_byte(output, '+', offset);
        uint64_t range_end_offset = string_find_byte(output, ' ', plus_offset);
        String range = string_slice(output, plus_offset + 1, range_end_offset);
        uint64_t comma_offset = string_find_byte(range, ',', 0);
        uint64_t first = 0;
        uint64_t count = 1;
        CHECK(string_parse_uint64(string_slice(range, 0, minimum(comma_offset, range.size)), &first));
        if (comma_offset != INVALID_OFFSET)
            CHECK(string_parse_uint64(string_slice(range, comma_offset + 1, range.size), &count));
        ASSERT(target_count < TARGET_LIMIT);
        target_lines[target_count] = minimum(count == 0 ? first : first - 1, line_count - 1);
        target_count += 1;
        offset = end_offset + 1;
    }
}

static uint64_t caret_line(const Tab *tab) {
    const Document *document = &app.documents[tab->document_index].document;
    const View *view = &tab->view;
    const Selection *selection = &view->selections.items[view->main_selection_index];
    CHECK(view->selections.count == 1 && selection->anchor_offset == selection->caret_offset);
    uint64_t line = document_line_at_offset(document, selection->caret_offset);
    CHECK(document_line_range(document, line).start_offset == selection->caret_offset);
    return line;
}

static void put_caret(Tab *tab, uint64_t line, bool is_at_line_end) {
    Document *document = &app.documents[tab->document_index].document;
    LineRange range = document_line_range(document, line);
    uint64_t offset = is_at_line_end ? range.content_end_offset : range.start_offset;
    view_select_range(&tab->view, document, offset, offset);
    status_line_set_message(&app, MessageKind::Information, {});
}

// From every line of the document: NextHunk and PreviousHunk go where the model says.
static void check_from_every_line(uint32_t tab_index, String directory, const char *path) {
    Tab *tab = &app.tabs[tab_index];
    uint64_t line_count = document_line_count(&app.documents[tab->document_index].document);
    read_target_lines(directory, path, line_count);
    CHECK(target_count > 0 && tab_hunks_equal_git_diff(tab_index, directory, "HEAD", path));
    for (uint64_t line = 0; line < line_count; line += 1) {
        for (uint32_t direction = 0; direction < 2; direction += 1) {
            bool is_forward = direction == 0;
            uint64_t expected_line = is_forward ? target_lines[0] : target_lines[target_count - 1];
            bool has_wrapped = true;
            for (uint32_t index = 0; index < target_count; index += 1) {
                uint32_t target_index = is_forward ? index : target_count - 1 - index;
                bool is_beyond = is_forward ? target_lines[target_index] > line : target_lines[target_index] < line;
                if (!is_beyond) continue;
                expected_line = target_lines[target_index];
                has_wrapped = false;
                break;
            }
            put_caret(tab, line, line % 2 == 1);
            CHECK(run(is_forward ? "key F7" : "key Shift+F7"));
            uint64_t found_line = caret_line(tab);
            const char *wrap_message =
                is_forward ? "no hunk below: went on at the first hunk" : "no hunk above: went on at the last hunk";
            bool is_right = found_line == expected_line && message_is(has_wrapped ? wrap_message : "");
            CHECK(is_right);
            if (!is_right) {
                fprintf(stderr, "%s from line %llu: at line %llu, expected %llu, wrapped %d\n",
                        is_forward ? "next" : "previous", (unsigned long long)line, (unsigned long long)found_line,
                        (unsigned long long)expected_line, has_wrapped);
            }
        }
    }
}

static void write_numbered(String directory, const char *name, uint32_t line_count) {
    git(directory, "for i in $(seq 1 %u); do echo \"line $i\"; done > %s", line_count, name);
}

static void test_hunk_commands() {
    String directory = repository_create("hunks", "");
    write_numbered(directory, "every-kind.txt", 60);
    write_numbered(directory, "ends.txt", 12);
    write_file(directory, "one-line.txt", "alpha\nbeta\n");
    write_file(directory, "same.txt", "same\n");
    commit_all(directory, "first");
    // Added at the first line, modified, removed, added, modified with lines removed, removed at the end.
    git(directory,
        "sed -e '1i\\\nnew first\\\nnew second\n' -e '10s/.*/changed/' -e '20,22d' -e '40a\\\nadded\\\nadded too\n' "
        "-e '50,52c\\\nthree became one\n' -e '58,60d' every-kind.txt > edited && mv edited every-kind.txt");
    // Hunks at the first and at the last line, and the lines at the end removed with their line terminator.
    git(directory, "sed -e '1s/.*/first changed/' -e '12s/.*/last changed/' ends.txt > edited && mv edited ends.txt");
    git(directory, "printf 'alpha' > one-line.txt");
    write_file(directory, "untracked.txt", "a\nb\n");

    app_begin(1200, 800, 2.0f, &directory, 1);
    uint32_t tab_index = open_file(directory, "every-kind.txt");
    CHECK(app.tabs[tab_index].diff.hunks.count == 6);
    check_from_every_line(tab_index, directory, "every-kind.txt");

    // Around the whole file, in both directions.
    Tab *tab = &app.tabs[tab_index];
    read_target_lines(directory, "every-kind.txt", document_line_count(&app.documents[tab->document_index].document));
    put_caret(tab, 0, false);
    for (uint32_t step = 1; step <= target_count + 1; step += 1) {
        CHECK(run("key F7\nwait") && caret_line(tab) == target_lines[step % target_count]);
        // The message of a wrap goes with the next hunk command.
        CHECK(message_is(step == target_count ? "no hunk below: went on at the first hunk" : ""));
    }
    for (uint32_t step = 0; step <= target_count; step += 1) {
        CHECK(run("key Shift+F7\nwait") && caret_line(tab) == target_lines[(2 * target_count - step) % target_count]);
    }
    // A hunk with removed lines: its ghost rows are above the caret, inside the viewport.
    put_caret(tab, target_lines[4] - 3, false);
    CHECK(run("key F7\nwait") && caret_line(tab) == target_lines[4]);
    save_frame("project_git_next_hunk");

    tab_index = open_file(directory, "ends.txt");
    CHECK(app.tabs[tab_index].diff.hunks.count == 2);
    check_from_every_line(tab_index, directory, "ends.txt");
    tab_index = open_file(directory, "one-line.txt");
    tab = &app.tabs[tab_index];
    // The line behind the only line is removed, and the only line lost its line terminator, which
    // makes it another line: one hunk of both base lines against the one line.
    DiffHunk both_lines = {0, 2, 0, 1};
    CHECK(tab->diff.hunks.count == 1 && memcmp(&tab->diff.hunks.items[0], &both_lines, sizeof(DiffHunk)) == 0);
    CHECK(run("key Command+Right\nkey F7\nwait") && caret_line(tab) == 0);
    CHECK(message_is("no hunk below: went on at the first hunk"));
    CHECK(run("key Command+Right\nkey Shift+F7\nwait") && caret_line(tab) == 0);
    CHECK(message_is("no hunk above: went on at the last hunk"));

    // Nothing to go to.
    tab_index = open_file(directory, "same.txt");
    CHECK(run("key F7\nwait") && message_is("same.txt does not differ from the base: no hunks"));
    CHECK(run("key Shift+F7\nwait") && message_is("same.txt does not differ from the base: no hunks"));
    CHECK(caret_line(&app.tabs[tab_index]) == 0);
    tab_index = open_file(directory, "untracked.txt");
    put_caret(&app.tabs[tab_index], 2, false);
    CHECK(run("key F7\nwait") && caret_line(&app.tabs[tab_index]) == 0);
    CHECK(run("key Command+N\nwait") && run("key F7\nwait"));
    CHECK(message_is("untitled is not compared with a base: no hunks"));
    app_end();
}

// The row of the hunk is about a third of the viewport below its top.
static void test_scroll_to_a_third() {
    String directory = repository_create("third", "");
    write_numbered(directory, "long.txt", 3000);
    commit_all(directory, "first");
    git(directory,
        "sed -e '1500a\\\nadded in the middle\n' -e '2990s/.*/changed near the end/' -e '3s/.*/changed near the top/' "
        "long.txt > edited && mv edited long.txt");
    app_begin(1200, 800, 2.0f, &directory, 1);
    uint32_t tab_index = open_file(directory, "long.txt");
    Tab *tab = &app.tabs[tab_index];
    const Document *document = &app.documents[tab->document_index].document;
    float row_height = app.ui.metrics.row_height > 0.0f ? app.ui.metrics.cell_height : 1.0f;
    uint64_t row_count = (uint64_t)(app.layout.editor_area.height / row_height);
    CHECK(row_count >= 12);
    put_caret(tab, 100, false);
    CHECK(run("key F7\nwait") && caret_line(tab) == 1500);
    uint64_t top_line = document_line_at_offset(document, tab->view.scroll.top_offset);
    CHECK(!tab->view.scroll.is_top_ghost && 1500 - top_line >= row_count / 4 && 1500 - top_line <= row_count / 2);
    printf("  the hunk at line 1501 is on row %llu of %llu\n", (unsigned long long)(1500 - top_line),
           (unsigned long long)row_count);
    // Near the ends the view scrolls as far as it can.
    CHECK(run("key F7\nwait") && caret_line(tab) == 2990);
    top_line = document_line_at_offset(document, tab->view.scroll.top_offset);
    CHECK(2990 - top_line >= row_count / 4 && 2990 - top_line <= row_count / 2);
    CHECK(run("key F7\nwait") && caret_line(tab) == 2 && message_is("no hunk below: went on at the first hunk"));
    CHECK(document_line_at_offset(document, tab->view.scroll.top_offset) == 0);
    // A view scrolled sideways comes back to the start of the line.
    tab->view.scroll.first_cell = 40.0f;
    CHECK(run("key Shift+F7\nwait") && caret_line(tab) == 2990 && tab->view.scroll.first_cell == 0.0f);
    app_end();
}

static String pixels_without_message() {
    status_line_set_message(&app, MessageKind::Information, {});
    app.is_draw_needed = true;
    app_run_until_idle(&app);
    return frame_pixels(&files.arena);
}

static void test_ghost_rows() {
    String directory = repository_create("ghost", "");
    write_numbered(directory, "a.txt", 20);
    write_numbered(directory, "b.txt", 20);
    commit_all(directory, "first");
    git(directory, "sed -e '5,8d' a.txt > edited && mv edited a.txt && sed -e '5,8d' b.txt > edited && mv edited b.txt");
    app_begin(1200, 800, 2.0f, &directory, 1);
    uint32_t a_index = open_file(directory, "a.txt");
    uint32_t b_index = open_file(directory, "b.txt");
    CHECK(app.settings.should_show_ghost_rows && project_git_tab_shows_ghost_rows(&app, a_index));
    uint64_t used_size = files.arena.used_size;
    String shown = pixels_without_message();
    CHECK(run("key Option+Command+G\nwait") && !project_git_tab_shows_ghost_rows(&app, b_index));
    CHECK(message_is("b.txt: removed lines are only marked in the gutter"));
    CHECK(project_git_tab_shows_ghost_rows(&app, a_index));
    save_frame("project_git_ghost_rows_hidden");
    String hidden = pixels_without_message();
    CHECK(shown.size == hidden.size && memcmp(shown.data, hidden.data, shown.size) != 0);
    CHECK(run("key Option+Command+G\nwait") && project_git_tab_shows_ghost_rows(&app, b_index));
    CHECK(message_is("b.txt: removed lines are shown as ghost rows"));
    String shown_again = pixels_without_message();
    CHECK(shown.size == shown_again.size && memcmp(shown.data, shown_again.data, shown.size) == 0);
    // The setting is where a tab starts from; a tab that chose keeps its choice.
    app.settings.should_show_ghost_rows = false;
    CHECK(!project_git_tab_shows_ghost_rows(&app, a_index) && project_git_tab_shows_ghost_rows(&app, b_index));
    CHECK(run("key Control+Tab\nwait") && app_active_tab(&app) == a_index);
    CHECK(run("key Option+Command+G\nwait") && project_git_tab_shows_ghost_rows(&app, a_index));
    arena_rewind(&files.arena, used_size);
    app_end();
}

static bool view_begins_at_first_ghost_row(const Tab *tab) {
    const ScrollPosition *scroll = &tab->view.scroll;
    return scroll->is_top_ghost && scroll->top_ghost_offset == 0 && scroll->top_offset == 0;
}

static bool view_begins_at_first_line(const Tab *tab) {
    return !tab->view.scroll.is_top_ghost && tab->view.scroll.top_offset == 0;
}

static bool first_hunk_has_ghost_rows_above_first_line(const Tab *tab, uint64_t base_line_count) {
    const DocumentDiff *diff = &tab->diff;
    return diff->has_hunks && !diff->needs_compute && diff->hunks.count > 0 &&
           diff->hunks.items[0].document_first_line == 0 && diff->hunks.items[0].base_line_count == base_line_count;
}

// Ghost rows above the first line: a view that is still as its tab was opened goes to them when a
// diff brings them. A view that was moved stays, and so does the view of a tab that had them.
static void test_ghost_rows_above_the_first_line() {
    String directory = repository_create("above", "");
    write_numbered(directory, "removed.txt", 40);
    write_numbered(directory, "modified.txt", 40);
    write_numbered(directory, "below.txt", 40);
    write_numbered(directory, "base.txt", 40);
    commit_all(directory, "first");
    git(directory, "git tag v1 && sed -e '1s/.*/changed in the second commit/' base.txt > edited && mv edited base.txt");
    commit_all(directory, "second");
    git(directory, "sed -e '1,3d' removed.txt > edited && mv edited removed.txt && "
                   "sed -e '1s/.*/changed/' modified.txt > edited && mv edited modified.txt && "
                   "sed -e '5,8d' below.txt > edited && mv edited below.txt");
    app_begin(1200, 800, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);

    Tab *tab = &app.tabs[open_file(directory, "removed.txt")];
    CHECK(first_hunk_has_ghost_rows_above_first_line(tab, 3) && view_begins_at_first_ghost_row(tab));
    save_frame("project_git_ghost_rows_above_first_line");
    // Scrolled back to the first line: a diff that finds the same ghost rows again leaves the view there.
    put_caret(tab, 5, false);
    CHECK(run("text x"));
    put_caret(tab, 0, false);
    tab->view.scroll = {};
    CHECK(tab->diff.needs_compute && run("wait"));
    CHECK(first_hunk_has_ghost_rows_above_first_line(tab, 3) && tab->diff.hunks.count == 2);
    CHECK(view_begins_at_first_line(tab));

    tab = &app.tabs[open_file(directory, "modified.txt")];
    CHECK(first_hunk_has_ghost_rows_above_first_line(tab, 1) && view_begins_at_first_ghost_row(tab));
    tab = &app.tabs[open_file(directory, "below.txt")];
    CHECK(tab->diff.has_hunks && tab->diff.hunks.count == 1 && view_begins_at_first_line(tab));

    // Another base brings ghost rows above the first line: to a view that was moved, which stays,
    // and to one that is as it was opened.
    tab = &app.tabs[open_file(directory, "base.txt")];
    CHECK(tab->diff.has_hunks && tab->diff.hunks.count == 0 && view_begins_at_first_line(tab));
    put_caret(tab, 2, false);
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "v1"));
    CHECK(first_hunk_has_ghost_rows_above_first_line(tab, 1) && view_begins_at_first_line(tab));
    CHECK(choose_base(project_index, ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""));
    CHECK(tab->diff.has_hunks && tab->diff.hunks.count == 0);
    put_caret(tab, 0, false);
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "v1"));
    CHECK(first_hunk_has_ghost_rows_above_first_line(tab, 1) && view_begins_at_first_ghost_row(tab));
    app_end();
}

static uint64_t random_state = 0x9E3779B97F4A7C15ull;
static uint64_t random_next() {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

static bool choice_survives_text(const ProjectGitBaseChoice *choice, const char *expected_text) {
    static uint8_t bytes[PROJECT_GIT_BASE_CHOICE_TEXT_SIZE_LIMIT];
    static ProjectGitBaseChoice parsed;
    StringBuilder text = {bytes, 0, sizeof(bytes), false};
    project_git_base_choice_append_text(&text, choice);
    if (text.is_truncated) return false;
    if (expected_text != nullptr && !string_equals(string_builder_string(&text), string_from_c_string(expected_text)))
        return false;
    if (!project_git_base_choice_parse(string_builder_string(&text), &parsed)) return false;
    return parsed.kind == choice->kind &&
           (choice->kind == ProjectGitBaseKind::Head ||
            (parsed.ref_kind == choice->ref_kind && parsed.ref_name_size == choice->ref_name_size &&
             memcmp(parsed.ref_name, choice->ref_name, choice->ref_name_size) == 0));
}

static void test_base_choice_text() {
    static ProjectGitBaseChoice choice;
    choice = {};
    CHECK(choice_survives_text(&choice, "head"));
    choice.kind = ProjectGitBaseKind::MergeBase;
    choice.ref_kind = GitRefKind::RemoteBranch;
    memcpy(choice.ref_name, "origin/main", 11);
    choice.ref_name_size = 11;
    CHECK(choice_survives_text(&choice, "merge-base remote-branch origin/main"));
    choice.kind = ProjectGitBaseKind::RefTip;
    choice.ref_kind = GitRefKind::Tag;
    CHECK(choice_survives_text(&choice, "tip tag origin/main"));
    choice.ref_kind = GitRefKind::LocalBranch;
    CHECK(choice_survives_text(&choice, "tip branch origin/main"));

    const GitRefKind ref_kinds[3] = {GitRefKind::LocalBranch, GitRefKind::RemoteBranch, GitRefKind::Tag};
    for (uint32_t round = 0; round < 2000; round += 1) {
        choice = {};
        choice.kind = round % 2 == 0 ? ProjectGitBaseKind::RefTip : ProjectGitBaseKind::MergeBase;
        choice.ref_kind = ref_kinds[random_next() % 3];
        choice.ref_name_size = round == 0 ? PROJECT_GIT_REF_NAME_SIZE_LIMIT : 1 + (uint32_t)(random_next() % 200);
        for (uint32_t index = 0; index < choice.ref_name_size; index += 1) {
            uint8_t byte = (uint8_t)(0x21 + random_next() % (0x100 - 0x21));
            choice.ref_name[index] = byte == 0x7F ? '~' : byte;
        }
        CHECK(choice_survives_text(&choice, nullptr));
    }

    const char *refused[] = {"",
                             "HEAD",
                             "head ",
                             "tip",
                             "tip branch",
                             "tip branch ",
                             "tip  main",
                             "tip twig main",
                             "base branch main",
                             "tip branch a b",
                             "merge-base tag a\tb",
                             "tip branch main\n"};
    for (uint32_t index = 0; index < sizeof(refused) / sizeof(refused[0]); index += 1) {
        choice.kind = ProjectGitBaseKind::RefTip;
        CHECK(!project_git_base_choice_parse(string_from_c_string(refused[index]), &choice));
        CHECK(choice.kind == ProjectGitBaseKind::Head && choice.ref_name_size == 0);
    }
    static uint8_t long_text[PROJECT_GIT_REF_NAME_SIZE_LIMIT + 64];
    memset(long_text, 'x', sizeof(long_text));
    memcpy(long_text, "tip branch ", 11);
    CHECK(project_git_base_choice_parse({long_text, 11 + PROJECT_GIT_REF_NAME_SIZE_LIMIT}, &choice));
    CHECK(!project_git_base_choice_parse({long_text, 12 + PROJECT_GIT_REF_NAME_SIZE_LIMIT}, &choice));
    // Bytes of any kind: refused or taken, never more.
    for (uint32_t round = 0; round < 20000; round += 1) {
        uint8_t noise[48];
        uint32_t size = (uint32_t)(random_next() % sizeof(noise));
        const char *starts[4] = {"tip branch ", "merge-base tag ", "tip remote-branch ", ""};
        const char *start = starts[random_next() % 4];
        uint32_t start_size = minimum((uint32_t)strlen(start), size);
        memcpy(noise, start, start_size);
        for (uint32_t index = start_size; index < size; index += 1) noise[index] = (uint8_t)random_next();
        bool is_parsed = project_git_base_choice_parse({noise, size}, &choice);
        CHECK(is_parsed ? choice_survives_text(&choice, nullptr) : choice.kind == ProjectGitBaseKind::Head);
    }
}

// What the session keeps of a project and gives back to it.
static void test_session_text() {
    String directory = repository_create("session", "");
    write_file(directory, "notes.txt", "one\n");
    commit_all(directory, "first");
    git(directory, "git tag v1");
    write_file(directory, "notes.txt", "one\ntwo\n");
    commit_all(directory, "second");
    app_begin(800, 480, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    static uint8_t bytes[PROJECT_GIT_BASE_CHOICE_TEXT_SIZE_LIMIT];
    StringBuilder text = {bytes, 0, sizeof(bytes), false};
    project_git_append_session_text(&app, project_index, &text);
    CHECK(text.size == 0);
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "v1"));
    project_git_append_session_text(&app, project_index, &text);
    CHECK(string_equals(string_builder_string(&text), string_literal("tip tag v1")));
    app_end();

    app_begin(800, 480, 2.0f, &directory, 1);
    project_index = project_of(directory);
    project_git_restore_session_text(&app, project_index, string_builder_string(&text));
    uint32_t tab_index = open_file(directory, "notes.txt");
    const ProjectGitBaseChoice *choice = &app.projects[project_index].git.base_choice;
    CHECK(choice->kind == ProjectGitBaseKind::RefTip && choice->ref_kind == GitRefKind::Tag &&
          string_equals({choice->ref_name, choice->ref_name_size}, string_literal("v1")));
    CHECK(base_commit_is(project_index, directory, "v1") &&
          tab_hunks_equal_git_diff(tab_index, directory, "v1", "notes.txt"));
    // A text that is no choice changes nothing.
    project_git_restore_session_text(&app, project_index, string_literal("tip twig v1"));
    app_run_until_idle(&app);
    CHECK(choice->kind == ProjectGitBaseKind::RefTip && base_commit_is(project_index, directory, "v1"));
    app_end();
}

int main() {
    project_git_tests_begin();

    test_hunk_commands();
    end_test("hunk_commands");
    test_scroll_to_a_third();
    end_test("scroll_to_a_third");
    test_ghost_rows();
    end_test("ghost_rows");
    test_ghost_rows_above_the_first_line();
    end_test("ghost_rows_above_the_first_line");
    test_base_choice_text();
    end_test("base_choice_text");
    test_session_text();
    end_test("session_text");

    project_git_tests_end();
    return test_finish("app_project_git_commands");
}
