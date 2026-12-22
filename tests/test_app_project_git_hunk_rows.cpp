#include "test_app_file_ends.h"
#include "test_app_project_git_model.h"

// NextHunk and PreviousHunk from every line, with soft wrap off and on and ghost rows shown and
// hidden: the caret goes to the line a model of git's hunks names, and the rows of the layout say
// that the line is inside the viewport with the ghost rows of its hunk above it.

static DiffHunk model_hunks[MODEL_HUNK_LIMIT];
static uint32_t model_hunk_count;

static uint64_t model_hunk_line(uint32_t index, uint64_t line_count) {
    return minimum(model_hunks[index].document_first_line, line_count - 1);
}

// Where the command goes from `line`: the nearest hunk line below or above it, else the first or
// the last one.
static uint64_t model_target_line(uint64_t line, uint64_t line_count, bool is_forward, bool *has_wrapped) {
    *has_wrapped = false;
    for (uint32_t step = 0; step < model_hunk_count; step += 1) {
        uint32_t index = is_forward ? step : model_hunk_count - 1 - step;
        uint64_t hunk_line = model_hunk_line(index, line_count);
        if (is_forward ? hunk_line > line : hunk_line < line) return hunk_line;
    }
    *has_wrapped = true;
    return model_hunk_line(is_forward ? 0 : model_hunk_count - 1, line_count);
}

struct ModelViewport {
    uint64_t caret_row;         // the first row of the line of the caret, counted from the row at the top
    uint64_t ghost_row_count;   // ghost rows directly above that row, at or below the top
    uint64_t last_row;          // the last row of the layout, counted the same way
    bool is_top_found;
    bool is_caret_found;
    uint32_t viewport_row_count;
};

// Counts the rows from the row the view is scrolled to down to the line of the caret.
static ModelViewport model_viewport(uint32_t tab_index) {
    static RowIterator iterator;
    Tab *tab = &app.tabs[tab_index];
    const Document *document = &app.documents[tab->document_index].document;
    Settings settings = {};
    bool has_hunks = false;
    Layout layout = model_tab_layout(tab_index, &settings, &has_hunks);
    ModelViewport viewport = {};
    viewport.viewport_row_count =
        editor_area_geometry(&app.ui.metrics, app.layout.editor_area, document_line_count(document), &settings)
            .viewport_row_count;
    const ScrollPosition *scroll = &tab->view.scroll;
    uint64_t caret_offset = tab->view.selections.items[tab->view.main_selection_index].caret_offset;
    uint64_t caret_line = document_line_at_offset(document, caret_offset);
    row_iterator_set_at_offset(&iterator, &layout, 0, false);
    while (row_iterator_previous(&iterator)) {}
    uint64_t row_index = 0;
    uint64_t top_row_index = 0;
    uint64_t ghost_run = 0;
    do {
        const Row *row = &iterator.row;
        uint64_t top_offset = scroll->is_top_ghost ? scroll->top_ghost_offset : scroll->top_offset;
        bool is_top = !viewport.is_top_found && row->position.is_ghost == scroll->is_top_ghost &&
                      row->start_offset <= top_offset &&
                      (top_offset < row->end_offset || (row->is_line_end && top_offset == row->end_offset));
        if (is_top) {
            viewport.is_top_found = true;
            top_row_index = row_index;
            ghost_run = 0;
        }
        if (!row->position.is_ghost && row->position.line == caret_line && row->is_line_start) {
            viewport.is_caret_found = true;
            viewport.caret_row = row_index - top_row_index;
            viewport.ghost_row_count = viewport.is_top_found ? ghost_run : 0;
        }
        ghost_run = row->position.is_ghost ? ghost_run + 1 : 0;
        row_index += 1;
    } while (row_iterator_next(&iterator));
    viewport.last_row = row_index - 1 - top_row_index;
    return viewport;
}

static void put_caret(uint32_t tab_index, uint64_t line) {
    Tab *tab = &app.tabs[tab_index];
    const Document *document = &app.documents[tab->document_index].document;
    LineRange range = document_line_range(document, line);
    // Somewhere inside the line: the command goes by the line.
    uint64_t offset = range.start_offset + (range.content_end_offset - range.start_offset) / 2;
    view_select_range(&tab->view, document, offset, offset);
}

static void check_from_every_line(uint32_t tab_index, String base_text, const char *setting_words) {
    Tab *tab = &app.tabs[tab_index];
    const Document *document = &app.documents[tab->document_index].document;
    uint64_t used_size = git_arena.used_size;
    String document_text = document_bytes(document, &git_arena);
    model_hunk_count = model_git_hunks(base_text, document_text, model_hunks);
    uint64_t line_count = document_line_count(document);
    CHECK(model_hunk_count > 0 && model_hunk_count == tab->diff.hunks.count);
    uint32_t failure_count = 0;
    for (uint64_t line = 0; line < line_count && failure_count < 5; line += 1) {
        for (uint32_t direction = 0; direction < 2; direction += 1) {
            bool is_forward = direction == 0;
            bool has_wrapped = false;
            uint64_t expected_line = model_target_line(line, line_count, is_forward, &has_wrapped);
            put_caret(tab_index, line);
            CHECK(run(is_forward ? "key F7" : "key Shift+F7"));
            const Selection *selection = &tab->view.selections.items[tab->view.main_selection_index];
            uint64_t found_line = document_line_at_offset(document, selection->caret_offset);
            bool is_at_line = found_line == expected_line && tab->view.selections.count == 1 &&
                              selection->caret_offset == selection->anchor_offset &&
                              selection->caret_offset == document_line_range(document, found_line).start_offset;
            const char *wrap_message =
                is_forward ? "no hunk below: went on at the first hunk" : "no hunk above: went on at the last hunk";
            bool is_said = message_is(has_wrapped ? wrap_message : "");

            // The base lines of the hunk in front of the line: their ghost rows stand above it.
            uint64_t base_line_count = 0;
            for (uint32_t index = 0; index < model_hunk_count; index += 1) {
                if (model_hunks[index].document_first_line == expected_line)
                    base_line_count = model_hunks[index].base_line_count;
            }
            ModelViewport viewport = model_viewport(tab_index);
            // A third of the viewport below its top, or lower where the view cannot scroll further:
            // the end of the document is inside the viewport then.
            bool is_at_end = viewport.last_row < viewport.viewport_row_count;
            bool is_shown = viewport.is_top_found && viewport.is_caret_found &&
                            viewport.caret_row < viewport.viewport_row_count &&
                            (viewport.caret_row <= viewport.viewport_row_count / 3 + 1 || is_at_end);
            bool has_ghost_rows = project_git_tab_shows_ghost_rows(&app, tab_index);
            // Every base line has at least one ghost row; a third of the viewport is what the command shows of them.
            uint64_t expected_ghost_rows = has_ghost_rows ? minimum<uint64_t>(base_line_count, viewport.caret_row) : 0;
            bool has_rows_above =
                has_ghost_rows ? viewport.ghost_row_count >= expected_ghost_rows : viewport.ghost_row_count == 0;
            CHECK(is_at_line && is_said && is_shown && has_rows_above);
            if (!(is_at_line && is_said && is_shown && has_rows_above)) {
                failure_count += 1;
                fprintf(stderr,
                        "%s, %s from line %llu: at line %llu (the model: %llu, wrapped %d), row %llu of %u with %llu "
                        "ghost rows above (the model: at least %llu), top found %d\n",
                        setting_words, is_forward ? "next" : "previous", (unsigned long long)line,
                        (unsigned long long)found_line, (unsigned long long)expected_line, has_wrapped,
                        (unsigned long long)viewport.caret_row, viewport.viewport_row_count,
                        (unsigned long long)viewport.ghost_row_count, (unsigned long long)expected_ghost_rows,
                        viewport.is_top_found);
            }
        }
    }
    arena_rewind(&git_arena, used_size);
}

static void test_every_line_in_every_setting() {
    String directory = repository_create("rows", "");
    // Lines of every length up to several rows of a narrow viewport, so that soft wrap matters.
    git(directory, "awk 'BEGIN { for (i = 1; i <= 90; i++) { printf \"line %%d\", i; "
                   "for (j = 0; j < (i %% 7) * 25; j++) printf \" w%%d\", j; printf \"\\n\" } }' > a.txt");
    commit_all(directory, "first");
    // Added at the top, modified, removed, added, more lines replaced by fewer, a long run removed, removed at the end.
    git(directory,
        "sed -e '1i\\\nnew first\\\nnew second\n' -e '10s/.*/changed/' -e '20,22d' -e '40a\\\nadded\\\nadded too\n' "
        "-e '50,53c\\\nfour became one\n' -e '60,84d' -e '88,90d' a.txt > edited && mv edited a.txt");
    String base_text = base_file_bytes(directory, "HEAD", "a.txt");

    app_begin(700, 420, 1.0f, &directory, 1);
    uint32_t tab_index = open_file(directory, "a.txt");
    CHECK(tab_hunks_equal_git_diff(tab_index, directory, "HEAD", "a.txt"));
    const char *words[4] = {"no wrap, ghost rows", "wrap, ghost rows", "no wrap, no ghost rows", "wrap, no ghost rows"};
    for (uint32_t setting = 0; setting < 4; setting += 1) {
        app.settings.should_wrap_lines = setting % 2 == 1;
        app.settings.should_show_ghost_rows = setting < 2;
        CHECK(run("wait") && project_git_tab_shows_ghost_rows(&app, tab_index) == (setting < 2));
        check_from_every_line(tab_index, base_text, words[setting]);
    }
    // The choice of the tab against the setting.
    CHECK(run("key Option+Command+G\nwait") && project_git_tab_shows_ghost_rows(&app, tab_index));
    status_line_set_message(&app, MessageKind::Information, {});
    check_from_every_line(tab_index, base_text, "wrap, ghost rows chosen for the tab");

    // Unsaved edits move the hunks: the model follows the document.
    CHECK(run("key Command+Up\nkey Return\nkey Return\nkey Command+Down\ntext typed at the end\nwait"));
    check_from_every_line(tab_index, base_text, "after edits");
    app_end();
    end_test("every_line_in_every_setting");
}

// Two hunks around the last line that has text: lines removed in front of it, and behind it, where
// they stand in front of the empty last line.
static void test_hunks_around_the_last_line() {
    String directory = repository_create("last-line", "");
    write_file(directory, "a.txt", "one\ntwo\nthree\nfour\nfive\nsix\n");
    commit_all(directory, "first");
    write_file(directory, "a.txt", "one\nfour\n");
    String base_text = base_file_bytes(directory, "HEAD", "a.txt");
    app_begin(700, 420, 1.0f, &directory, 1);
    uint32_t tab_index = open_file(directory, "a.txt");
    const Tab *tab = &app.tabs[tab_index];
    CHECK(tab->diff.hunks.count == 2 && tab->diff.hunks.items[0].document_first_line == 1 &&
          tab->diff.hunks.items[1].document_first_line == 2);
    check_from_every_line(tab_index, base_text, "two hunks at the last line");
    app_end();
    end_test("hunks_around_the_last_line");
}

// Every pair of ends of test_app_file_ends.h that differs: the hunk commands from every line of the
// document, the empty last line included, with soft wrap off and on and ghost rows shown and hidden.
static void test_every_file_end() {
    file_ends_fill();
    String directory = repository_create("ends", "");
    git(directory, "git config core.autocrlf false");
    char name[32];
    for (uint32_t index = 0; index < file_end_count; index += 1) {
        snprintf(name, sizeof(name), "end-%u.txt", index);
        write_file(directory, name, file_ends[index].base_text);
    }
    commit_all(directory, "first");
    for (uint32_t index = 0; index < file_end_count; index += 1) {
        snprintf(name, sizeof(name), "end-%u.txt", index);
        write_file(directory, name, file_ends[index].document_text);
    }
    app_begin(700, 420, 1.0f, &directory, 1);
    uint32_t checked_count = 0;
    for (uint32_t index = 0; index < file_end_count; index += 1) {
        if (strcmp(file_ends[index].base_text, file_ends[index].document_text) == 0) continue;
        snprintf(name, sizeof(name), "end-%u.txt", index);
        uint32_t tab_index = open_file(directory, name);
        const char *words[4] = {"no wrap, ghost rows", "wrap, ghost rows", "no wrap, no ghost rows", "wrap, no ghost rows"};
        for (uint32_t setting = 0; setting < 4; setting += 1) {
            app.settings.should_wrap_lines = setting % 2 == 1;
            app.settings.should_show_ghost_rows = setting < 2;
            CHECK(run("wait"));
            status_line_set_message(&app, MessageKind::Information, {});
            char place[96];
            snprintf(place, sizeof(place), "%s, %s", name, words[setting]);
            check_from_every_line(tab_index, string_from_c_string(file_ends[index].base_text), place);
        }
        checked_count += 1;
        CHECK(run("key Command+W\nwait"));
    }
    CHECK(checked_count + 12 > file_end_count);
    app_end();
    end_test("every_file_end");
}

int main() {
    project_git_tests_begin();
    test_every_line_in_every_setting();
    test_hunks_around_the_last_line();
    test_every_file_end();
    project_git_tests_end();
    return test_finish("app_project_git_hunk_rows");
}
