#include <mach/mach.h>

#include "test_app_project_git_model.h"

// The memory the part takes for a project, its base and a tab comes back: when the project is
// closed the tables are empty, and neither a hundred rounds of opening and closing nor a thousand
// changes of the base make the footprint of the process grow.

static const char *BIG_NAME = "big.txt";

static uint64_t process_footprint_size() {
    task_vm_info_data_t info;
    mach_msg_type_number_t info_count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &info_count) != KERN_SUCCESS) return 0;
    return info.phys_footprint;
}

static double megabytes(uint64_t size) {
    return (double)size / (1024.0 * 1024.0);
}

static void write_big_file(String directory, uint32_t line_count, uint32_t changed_step) {
    FILE *file = fopen(test_c_string(path_in(directory, BIG_NAME)), "w");
    ASSERT(file != nullptr);
    for (uint32_t line = 0; line < line_count; line += 1) {
        fprintf(file, changed_step != 0 && line % changed_step == 0 ? "line %u, changed\n" : "line %u of the file\n", line);
    }
    fclose(file);
}

// Two commits, the first tagged v1: `file_count` small files, and a file of `line_count` lines of
// which every other line differs between the commits.
static String repository_with_two_bases(uint32_t file_count, uint32_t line_count) {
    String directory = repository_create("memory", "");
    String stream_path = path_in(directory, ".git/fixture-stream");
    FILE *stream = fopen(test_c_string(stream_path), "w");
    ASSERT(stream != nullptr);
    fprintf(stream, "commit refs/heads/main\ncommitter Fixture <fixture@example.com> 1700000000 +0000\ndata 6\nfiles\n\n");
    for (uint32_t index = 0; index < file_count; index += 1) {
        char content[32];
        int32_t size = snprintf(content, sizeof(content), "file %u\n", index);
        fprintf(stream, "M 100644 inline d%04u/f%06u.txt\ndata %d\n%s", index / 500, index, size, content);
    }
    fclose(stream);
    git(directory, "git fast-import --quiet < .git/fixture-stream && rm .git/fixture-stream && git reset -q --hard main");
    write_big_file(directory, line_count, 0);
    commit_all(directory, "first");
    git(directory, "git tag v1");
    write_big_file(directory, line_count, 2);
    git(directory, "git rm -q -r d0000 && echo more > more.txt");
    commit_all(directory, "second");
    return directory;
}

static bool tables_are_empty() {
    return used_repository_count() == 0 && used_base_count() == 0 && used_diff_base_count() == 0 &&
           used_changed_list_count() == 0 && used_document_count() == 0 && app.git_tables.base_picker.arena.used_size == 0;
}

static void test_memory_is_returned() {
    uint32_t file_count = (uint32_t)test_git_scale(4000, 1000);
    uint32_t line_count = (uint32_t)test_git_scale(50000, 4000);
    uint32_t round_count = (uint32_t)test_git_scale(100, 12);
    uint32_t change_count = (uint32_t)test_git_scale(1000, 60);
    String directory = repository_with_two_bases(file_count, line_count);
    // Less than one project with its tab holds: growth below it is no round that was kept. Under
    // Guard Malloc every allocation has pages of its own that the footprint does not tell apart.
    bool is_judged = !memory_is_guarded() && test_is_footprint_judged();
    uint64_t round_size_limit = is_judged ? 3ull * 1024 * 1024 : UINT64_MAX / 2;

    app_begin(900, 500, 1.0f, nullptr, 0);
    uint64_t closed_size = 0;
    uint64_t warm_closed_size = 0;
    uint64_t open_size = 0;
    for (uint32_t round = 0; round < round_count; round += 1) {
        open_path(directory);
        uint32_t project_index = project_of(directory);
        uint32_t tab_index = open_file(directory, BIG_NAME);
        if (round % 2 == 1) CHECK(choose_base(project_index, ProjectGitBaseKind::RefTip, GitRefKind::Tag, "v1"));
        project_git_request_changed_files(&app, project_index);
        app_run_until_idle(&app);
        const Tab *tab = &app.tabs[tab_index];
        CHECK(tab->diff.base_kind == DiffBaseKind::Present && tab->diff.has_hunks);
        CHECK(tab->diff.hunks.count == (round % 2 == 1 ? line_count / 2 : 0));
        CHECK(project_base(project_index) != nullptr &&
              project_base(project_index)->file_count == (round % 2 == 1 ? file_count + 1 : file_count - 500 + 2));
        // Compared with git in the first rounds only: the comparison takes memory of the test
        // itself, which the footprint counts.
        if (round < 2) CHECK(tab_matches_base(tab_index, directory, round % 2 == 1 ? "v1" : "HEAD", BIG_NAME));
        open_size = maximum(open_size, process_footprint_size());
        // The base choice goes back, so that every round opens the project as the first did.
        if (round % 2 == 1) CHECK(choose_base(project_index, ProjectGitBaseKind::Head, GitRefKind::LocalBranch, ""));
        CHECK(project_close(&app, project_index));
        app_run_until_idle(&app);
        CHECK(app.project_count == 0 && tables_are_empty());
        closed_size = process_footprint_size();
        if (round == maximum<uint32_t>(round_count / 10, 2)) warm_closed_size = closed_size;
    }
    bool is_returned = closed_size < warm_closed_size + round_size_limit;
    CHECK(is_returned);
    printf("  a project of %u files with a tab of %u lines: %.1f MB while open, %.1f MB closed\n", file_count, line_count,
           megabytes(open_size), megabytes(closed_size));
    printf("  the footprint after round %u and after round %u of opening and closing: %.1f MB and %.1f MB\n",
           maximum<uint32_t>(round_count / 10, 2) + 1, round_count, megabytes(warm_closed_size), megabytes(closed_size));

    // The base changes again and again: some changes find the jobs of the one before running.
    open_path(directory);
    uint32_t project_index = project_of(directory);
    uint32_t tab_index = open_file(directory, BIG_NAME);
    const Tab *tab = &app.tabs[tab_index];
    uint64_t warm_size = 0;
    uint64_t start_nanoseconds = time_now_nanoseconds();
    for (uint32_t change = 0; change < change_count; change += 1) {
        static ProjectGitBaseChoice choice;
        choice = {};
        choice.kind = change % 2 == 0 ? ProjectGitBaseKind::RefTip : ProjectGitBaseKind::Head;
        choice.ref_kind = change % 2 == 0 ? GitRefKind::Tag : GitRefKind::LocalBranch;
        if (change % 2 == 0) {
            memcpy(choice.ref_name, "v1", 2);
            choice.ref_name_size = 2;
        }
        CHECK(project_git_set_base_choice(&app, project_index, &choice));
        if (change % 4 < 2) {
            app_run_until_idle(&app);
            CHECK(used_base_count() == 1 && used_diff_base_count() == 1 && used_repository_count() == 1);
            CHECK(tab->diff.has_hunks && tab->diff.hunks.count == (change % 2 == 0 ? line_count / 2 : 0));
        } else {
            // Two frames, with whatever jobs ended meanwhile.
            static PlatformEvent events[8];
            for (uint32_t frame = 0; frame < 2; frame += 1) {
                uint32_t event_count = platform_wait_events(events, 8, 0.0);
                app_run_frame(&app, events, event_count);
            }
        }
        if (change == change_count / 10) warm_size = process_footprint_size();
    }
    app_run_until_idle(&app);
    uint64_t changed_size = process_footprint_size();
    is_returned = changed_size < warm_size + round_size_limit;
    CHECK(is_returned);
    CHECK(used_base_count() == 1 && used_diff_base_count() == 1 && used_repository_count() == 1);
    CHECK(tab_matches_base(tab_index, directory, "HEAD", BIG_NAME) && base_files_are(project_index, directory, "HEAD"));
    printf("  %u changes of the base took %.0f ms; the footprint after change %u and after the last: %.1f MB and %.1f MB\n",
           change_count, (double)(time_now_nanoseconds() - start_nanoseconds) / 1e6, change_count / 10 + 1,
           megabytes(warm_size), megabytes(changed_size));
    CHECK(project_close(&app, project_index));
    app_run_until_idle(&app);
    CHECK(tables_are_empty());
    uint64_t end_size = process_footprint_size();
    CHECK(end_size < warm_closed_size + round_size_limit);
    printf("  closed again: %.1f MB\n", megabytes(end_size));
    app_end();
    end_test("memory_is_returned");
}

int main() {
    project_git_tests_begin();
    test_memory_is_returned();
    project_git_tests_end();
    return test_finish("app_project_git_memory");
}
