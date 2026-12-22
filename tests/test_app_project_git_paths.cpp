#include "test_app_project_git_model.h"

// The file a tab is compared with is the file its document has now: a document that gets a file,
// or another one, by a save as is looked up in the base again.

static bool tab_is_settled(uint32_t tab_index) {
    const Tab *tab = &app.tabs[tab_index];
    return tab->git.load_job_index == INVALID_INDEX && tab->git.compute_job_index == INVALID_INDEX &&
           tab->git.next_diff_base_index == INVALID_INDEX && !tab->diff.needs_compute;
}

// True when the tab compares with the file `revision` has at `path` and its hunks turn that into the document.
static bool tab_compares_with(uint32_t tab_index, String directory, const char *revision, const char *path) {
    uint64_t used_size = git_arena.used_size;
    const Tab *tab = &app.tabs[tab_index];
    const DiffBase *diff_base = project_git_tab_diff_base(&app, tab_index);
    bool is_right = false;
    if (diff_base != nullptr && tab->diff.has_hunks && tab_is_settled(tab_index)) {
        String base_text = base_file_bytes(directory, revision, path);
        String document_text = document_bytes(&app.documents[tab->document_index].document, &git_arena);
        is_right = string_equals(document_bytes(&diff_base->document, &git_arena), base_text) &&
                   model_hunks_apply(tab->diff.hunks.items, tab->diff.hunks.count, base_text, document_text);
    }
    arena_rewind(&git_arena, used_size);
    return is_right;
}

static bool save_as(String directory, const char *name) {
    char script[4200];
    String path = path_in(directory, name);
    snprintf(script, sizeof(script), "choose %.*s\nkey Shift+Command+S\nwait", (int)path.size, (const char *)path.data);
    return run(script);
}

static void test_save_as() {
    String directory = repository_create("save-as", "");
    write_file(directory, "a.txt", "one\ntwo\nthree\nfour\n");
    write_file(directory, "b.txt", "one\nzwei\ndrei\nfour\nfive\nsix\n");
    commit_all(directory, "first");
    app_begin(900, 500, 1.0f, &directory, 1);
    uint32_t tab_index = open_file(directory, "a.txt");
    CHECK(run("key Command+Down\ntext seven\nkey Return\nwait"));
    CHECK(tab_compares_with(tab_index, directory, "HEAD", "a.txt") && app.tabs[tab_index].diff.hunks.count == 1);

    // The document becomes the file b.txt, which the base has with other lines.
    CHECK(save_as(directory, "b.txt"));
    CHECK(string_equals(app_document_name(&app, app.tabs[tab_index].document_index), string_literal("b.txt")));
    CHECK(tab_compares_with(tab_index, directory, "HEAD", "b.txt"));
    DiffHunk hunks[8];
    CHECK(model_git_hunks(string_literal("one\nzwei\ndrei\nfour\nfive\nsix\n"),
                          string_literal("one\ntwo\nthree\nfour\nseven\n"), hunks) == 2);
    CHECK(app.tabs[tab_index].diff.hunks.count == 2 &&
          memcmp(hunks, app.tabs[tab_index].diff.hunks.items, sizeof(DiffHunk) * 2) == 0);

    // A file the base does not have: every line is added.
    CHECK(save_as(directory, "c.txt"));
    const DocumentDiff *diff = &app.tabs[tab_index].diff;
    CHECK(tab_is_settled(tab_index) && diff->base_kind == DiffBaseKind::Absent && diff->hunks.count == 1);
    CHECK(diff->hunks.items[0].base_line_count == 0 && diff->hunks.items[0].document_line_count == 6);
    CHECK(used_diff_base_count() == 0);

    // And back to a file of the base.
    CHECK(run("key Command+W\nwait"));
    tab_index = open_file(directory, "c.txt");
    CHECK(save_as(directory, "a.txt"));
    CHECK(tab_compares_with(tab_index, directory, "HEAD", "a.txt") && app.tabs[tab_index].diff.hunks.count == 1);
    app_end();
    end_test("save_as");
}

// A document without a file is compared with nothing, and no job looks for its file.
static void test_untitled() {
    String directory = repository_create("untitled", "");
    write_file(directory, "a.txt", "one\ntwo\n");
    commit_all(directory, "first");
    app_begin(900, 500, 1.0f, &directory, 1);
    CHECK(run("key Command+N\nwait"));
    uint32_t tab_index = app_active_tab(&app);
    CHECK(tab_index != INVALID_INDEX && app.documents[app.tabs[tab_index].document_index].path_size == 0);
    uint32_t project_index = project_of(directory);
    // Every base the project gets would start a job for the tab.
    for (uint32_t round = 0; round < 3; round += 1) {
        git(directory, "echo %u > a.txt && git commit -q -a -m changed", round);
        PlatformEvent event = {};
        event.kind = PlatformEventKind::WindowFocus;
        app_run_frame(&app, &event, 1);
        event.is_focused = true;
        app_run_frame(&app, &event, 1);
        bool has_load_job = false;
        for (uint32_t frame = 0; frame < 20000 && (frame < 4 || app.jobs.started_count > 0); frame += 1) {
            app_run_frame(&app, nullptr, 0);
            has_load_job = has_load_job || app.tabs[tab_index].git.load_job_index != INVALID_INDEX;
            usleep(200);
        }
        CHECK(base_commit_is(project_index, directory, "HEAD") && !has_load_job);
        CHECK(app.tabs[tab_index].git.base_generation == app.projects[project_index].git.base_generation);
        CHECK(run("text typed\nwait"));
        CHECK(app.tabs[tab_index].diff.base_kind == DiffBaseKind::None && used_diff_base_count() == 0);
    }
    // It gets a file that the base has.
    CHECK(run("key Command+A\ntext 2\nkey Return\ntext three\nkey Return\nwait"));
    git(directory, "rm a.txt");
    CHECK(save_as(directory, "a.txt"));
    CHECK(tab_compares_with(tab_index, directory, "HEAD", "a.txt") && app.tabs[tab_index].diff.hunks.count == 1);
    app_end();
    end_test("untitled");
}

int main() {
    project_git_tests_begin();
    test_save_as();
    test_untitled();
    project_git_tests_end();
    return test_finish("app_project_git_paths");
}
