#include "test_app_project_git_fixture.h"

// The items project_git adds to the status line: branch, base, and the lines of the active tab.

static void draw() {
    app.is_draw_needed = true;
    app_run_until_idle(&app);
}

// "+a ~m -r" as three parts in the colors of the hunk markers.
static bool status_has_counts(uint64_t added_count, uint64_t modified_count, uint64_t removed_count) {
    char texts[3][32];
    snprintf(texts[0], sizeof(texts[0]), "+%llu", (unsigned long long)added_count);
    snprintf(texts[1], sizeof(texts[1]), " ~%llu", (unsigned long long)modified_count);
    snprintf(texts[2], sizeof(texts[2]), " -%llu", (unsigned long long)removed_count);
    ThemeColor colors[3] = {ThemeColor::DiffAddedText, ThemeColor::DiffModifiedText, ThemeColor::DiffRemovedText};
    for (uint32_t index = 0; index + 3 <= app.status_line.item_count; index += 1) {
        bool is_found = true;
        for (uint32_t part = 0; part < 3; part += 1) {
            const StatusItem *item = &app.status_line.items[index + part];
            is_found = is_found && string_equals({item->text, item->text_size}, string_from_c_string(texts[part])) &&
                       item->color == colors[part] && item->is_continuation == (part > 0);
        }
        if (is_found) return true;
    }
    fprintf(stderr, "the status line does not show +%llu ~%llu -%llu:", (unsigned long long)added_count,
            (unsigned long long)modified_count, (unsigned long long)removed_count);
    for (uint32_t index = 0; index < app.status_line.item_count; index += 1) {
        fprintf(stderr, " [%.*s]", (int)app.status_line.items[index].text_size,
                (const char *)app.status_line.items[index].text);
    }
    fprintf(stderr, "\n");
    return false;
}

// The counts of the tab against `git diff --numstat`, which counts a modified line once as added
// and once as removed.
static bool counts_match_numstat(uint32_t tab_index, String directory, const char *revision, const char *path) {
    char command[1024];
    snprintf(command, sizeof(command), "git diff --numstat '%s' -- '%s'", revision, path);
    String output = git_bytes(directory, command, 4096);
    uint64_t added_count = 0;
    uint64_t removed_count = 0;
    uint64_t tab_offset = string_find_byte(output, '\t', 0);
    if (tab_offset != INVALID_OFFSET) {
        uint64_t second_offset = string_find_byte(output, '\t', tab_offset + 1);
        CHECK(string_parse_uint64(string_slice(output, 0, tab_offset), &added_count));
        CHECK(string_parse_uint64(string_slice(output, tab_offset + 1, second_offset), &removed_count));
    }
    ProjectGitLineCounts counts = {};
    if (!project_git_tab_line_counts(&app, tab_index, &counts)) return false;
    return counts.added_count + counts.modified_count == added_count &&
           counts.removed_count + counts.modified_count == removed_count &&
           status_has_counts(counts.added_count, counts.modified_count, counts.removed_count);
}

static String repository_with_hunks(const char *name) {
    String directory = repository_create(name, "");
    write_file(directory, "poem.txt", "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\nnine\nten\neleven\ntwelve\n");
    write_file(directory, "lfs.bin",
               "version https://git-lfs.github.com/spec/v1\noid sha256:"
               "4d7a214614ab2935c943f9e0ff69d22eadbb8f32b1258daaa5e2ca24d17e2393\nsize 12345\n");
    commit_all(directory, "first");
    // Two lines added, two modified with one more removed, one removed.
    write_file(directory, "poem.txt", "zero\nhalf\none\ntwo\nthree\nFOUR\nFIVE\nseven\neight\nnine\nten\ntwelve\n");
    write_file(directory, "untracked.txt", "a\nb\nc\n");
    return directory;
}

// The rectangles of the frame drawn last that have the background of a control and lie in the
// status line.
static uint32_t status_control_background_count() {
    Color color = app.theme.colors[(uint32_t)ThemeColor::ControlBackground];
    uint32_t count = 0;
    for (uint64_t index = 0; index < app.draw_list.instances.count; index += 1) {
        const DrawInstance *instance = &app.draw_list.instances.items[index];
        bool has_color = instance->color.red == color.red && instance->color.green == color.green &&
                         instance->color.blue == color.blue && instance->color.alpha == color.alpha;
        bool is_in_status_line = instance->y >= app.layout.status_line.y;
        count += instance->kind == DrawKind::Rectangle && has_color && is_in_status_line ? 1 : 0;
    }
    return count;
}

static void test_items() {
    String directory = repository_with_hunks("items");
    app_begin(1800, 400, 2.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    // Without a tab: the branch and the base.
    draw();
    CHECK(app_active_tab(&app) == INVALID_INDEX && app.status_line.item_count == 2);
    CHECK(status_has_item("main") && status_has_item("base: HEAD"));
    const StatusItem *base_item = status_item_starting_with("base: ");
    CHECK(base_item != nullptr && base_item->command == Command::ChooseBase && base_item->color == ThemeColor::TextDim);
    // What can be pressed looks like a control also while the pointer is elsewhere: the base item,
    // and the button of the key list at the right end.
    CHECK(status_control_background_count() == 2);

    uint32_t tab_index = open_file(directory, "poem.txt");
    draw();
    CHECK(app.status_line.item_count > 4 && status_control_background_count() == 2);
    CHECK(tab_hunks_equal_git_diff(tab_index, directory, "HEAD", "poem.txt"));
    CHECK(status_has_counts(2, 2, 2) && counts_match_numstat(tab_index, directory, "HEAD", "poem.txt"));
    CHECK(status_has_item("main") && status_has_item("base: HEAD"));
    save_frame("project_git_status_line");

    // The counts follow the document.
    CHECK(run("key Command+Down\ntext thirteen\nkey Return\nwait"));
    CHECK(status_has_counts(3, 2, 2));
    CHECK(run("key Command+Z\nkey Command+Z\nwait") && status_has_counts(2, 2, 2));

    // A file that is not in the base, a file whose base cannot be compared, a document without a file.
    uint32_t untracked_index = open_file(directory, "untracked.txt");
    draw();
    CHECK(app_active_tab(&app) == untracked_index && status_has_counts(3, 0, 0));
    open_file(directory, "lfs.bin");
    draw();
    const StatusItem *problem_item = status_item_starting_with("no diff: ");
    CHECK(status_has_item("no diff: stored in Git LFS") && problem_item != nullptr &&
          problem_item->color == ThemeColor::WarningText);
    CHECK(run("key Command+N\nwait"));
    draw();
    CHECK(status_has_item("main") && status_has_item("base: HEAD"));
    CHECK(status_item_starting_with("+") == nullptr && status_item_starting_with("no diff") == nullptr &&
          status_item_starting_with("comparing") == nullptr);
    CHECK(run("key Command+W\nwait"));

    // Another branch at the same commit, a detached HEAD, a long name.
    git(directory, "git checkout -q -b topic");
    notice();
    draw();
    CHECK(status_has_item("topic") && !status_has_item("main"));
    git(directory, "git checkout -q --detach");
    notice();
    draw();
    char detached[64];
    String short_id = git(directory, "git rev-parse --short=7 HEAD");
    snprintf(detached, sizeof(detached), "detached %.*s", (int)short_id.size, (const char *)short_id.data);
    CHECK(short_id.size == 7 && status_has_item(detached));
    git(directory, "git checkout -q -b feature/a-branch-with-a-very-long-name-that-goes-on");
    notice();
    draw();
    CHECK(status_has_item("feature/a-branch-with-a-\xE2\x80\xA6"));
    // A name of wide characters is cut so that what stands behind it still fits into the item.
    const char *wide_name =
        "\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D"
        "\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D"
        "\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D\xE6\x9E\x9D";
    git(directory, "git branch '%s'", wide_name);
    CHECK(choose_base(project_index, ProjectGitBaseKind::MergeBase, GitRefKind::LocalBranch, wide_name));
    draw();
    char wide_item[128];
    snprintf(wide_item, sizeof(wide_item), "base: %.39s\xE2\x80\xA6 (merge base)", wide_name);
    CHECK(status_has_item(wide_item));

    // The base items.
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::LocalBranch, "main"));
    draw();
    CHECK(status_has_item("base: main"));
    CHECK(choose_base(project_index, ProjectGitBaseKind::MergeBase, GitRefKind::LocalBranch, "main"));
    draw();
    CHECK(status_has_item("base: main (merge base)"));
    CHECK(run("key Control+Tab\nwait"));
    while (!active_file_is("poem.txt")) CHECK(run("key Control+Tab\nwait"));
    CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::LocalBranch, "nowhere"));
    draw();
    base_item = status_item_starting_with("base: ");
    CHECK(base_item != nullptr && base_item->color == ThemeColor::WarningText && status_has_item("base: nowhere"));
    CHECK(status_has_item("no diff: the base ref is gone"));
    app_end();

    // No repository: that is said, and nothing else.
    String plain = test_path(&files, "plain");
    CHECK(mkdir(test_c_string(plain), 0755) == 0);
    write_file(plain, "notes.txt", "notes\n");
    app_begin(1800, 400, 2.0f, &plain, 1);
    open_file(plain, "notes.txt");
    draw();
    CHECK(status_item_starting_with("base") == nullptr && status_item_starting_with("comparing") == nullptr &&
          status_item_starting_with("+") == nullptr && status_has_item("Plain Text"));
    CHECK(status_has_item("no diff: no repository"));
    app_end();
}

// "comparing" until the first hunks are there.
static void test_comparing() {
    String directory = repository_create("comparing", "");
    uint64_t line_count = test_git_scale(400000, 20000);
    git(directory, "seq 1 %llu > numbers.txt", (unsigned long long)line_count);
    commit_all(directory, "first");
    git(directory, "seq 1 3 %llu > numbers.txt", (unsigned long long)line_count);
    app_begin(1800, 400, 2.0f, &directory, 1);
    CHECK(app_open_path(&app, path_in(directory, "numbers.txt")));
    uint32_t tab_index = tab_of(path_in(directory, "numbers.txt"));
    CHECK(tab_index != INVALID_INDEX);
    const Tab *tab = &app.tabs[tab_index];
    uint32_t comparing_frame_count = 0;
    uint32_t other_frame_count = 0;
    for (uint32_t frame = 0; frame < 100000 && !tab->diff.has_hunks; frame += 1) {
        app.is_draw_needed = true;
        app_run_frame(&app, nullptr, 0);
        if (tab->diff.has_hunks || !app.documents[tab->document_index].is_loaded) continue;
        if (status_has_item("comparing")) {
            comparing_frame_count += 1;
        } else {
            other_frame_count += 1;
        }
        usleep(200);
    }
    printf("  comparing in %u frames, something else in %u\n", comparing_frame_count, other_frame_count);
    CHECK(comparing_frame_count > 0 && other_frame_count == 0);
    draw();
    CHECK(tab->diff.has_hunks && counts_match_numstat(tab_index, directory, "HEAD", "numbers.txt"));
    app_end();
}

// In a row that gets narrower the items give way one at a time in the one order of
// app/status_line.h, and none comes back.
static void test_items_give_way_in_order() {
    String directory = repository_with_hunks("order");
    app_begin(1800, 400, 1.0f, &directory, 1);
    open_file(directory, "poem.txt");
    CHECK(run("key Shift+Right\nkey Option+Command+Down\nwait"));
    draw();
    const char *order[] = {"UTF-8",      "LF",   "4 spaces",        "Plain Text",   "+2",
                           "base: HEAD", "main", "1 byte selected", "2 selections", "line 2, column 2"};
    const uint32_t order_count = sizeof(order) / sizeof(order[0]);
    for (uint32_t index = 0; index < order_count; index += 1) {
        const StatusItem *item = status_item_starting_with(order[index]);
        CHECK(item != nullptr && !item->is_left_out);
        if (item == nullptr) {
            fprintf(stderr, "no item %s among", order[index]);
            for (uint32_t shown = 0; shown < app.status_line.item_count; shown += 1) {
                fprintf(stderr, " [%.*s]", (int)app.status_line.items[shown].text_size,
                        (const char *)app.status_line.items[shown].text);
            }
            fprintf(stderr, "\n");
            app_end();
            return;
        }
    }
    uint32_t left_out_count = 0;
    for (uint32_t width = 1800; width >= 60; width -= 6) {
        char step[64];
        snprintf(step, sizeof(step), "resize %u 400\nwait", width);
        CHECK(run(step));
        draw();
        uint32_t count = 0;
        while (count < order_count && status_item_starting_with(order[count])->is_left_out) count += 1;
        for (uint32_t index = count; index < order_count; index += 1) {
            CHECK(!status_item_starting_with(order[index])->is_left_out);
        }
        CHECK(count >= left_out_count && count <= left_out_count + 1);
        left_out_count = count;
        // A continuation goes with its item.
        for (uint32_t index = 1; index < app.status_line.item_count; index += 1) {
            const StatusItem *item = &app.status_line.items[index];
            if (item->is_continuation) CHECK(item->is_left_out == app.status_line.items[index - 1].is_left_out);
        }
    }
    CHECK(left_out_count == order_count);
    app_end();
}

int main() {
    project_git_tests_begin();

    test_items();
    end_test("items");
    test_items_give_way_in_order();
    end_test("items give way in order");
    test_comparing();
    end_test("comparing");

    project_git_tests_end();
    return test_finish("app_project_git_status");
}
