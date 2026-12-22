#include <time.h>

#include "platform/platform_test.h"
#include "test_app_project_git_fixture.h"

// The application while the system has not answered its watches yet: what changes on disk before
// the answer is shown once the answer is there, without any other event, and nothing waits for it.
// The delay of the tests stands for the busy system.

// A delay that does not end by itself: the test ends it.
constexpr uint64_t DELAY_HELD = 3600ull * 1000000000ull;
// For what only the system can make happen. A wait ends the moment its condition holds.
constexpr uint64_t DEADLINE_NANOSECONDS = 120ull * 1000000000ull;

static String settings_path;

// Takes the events of the platform for `milliseconds` and lets the application work on them: no
// event is made up, so what the application shows afterwards it learned from its watches.
static void run_for(uint64_t milliseconds) {
    pump_events(milliseconds);
}

// Every test runs twice. With `is_system_asked` the starts of the watches are held, the change is
// made on disk, and the delay ends: the system is asked and answers late. The system may tell a new
// watch of a change made just before it was asked, so that time passes first. Without it the
// watches are silent and each reports what a late answer makes it report, which shows what the
// application does with exactly that report and with nothing else.
static void starts_begin(bool is_system_asked) {
    app_watches_with_system = is_system_asked;
    platform_test_silence_watches(!is_system_asked);
    platform_test_set_watch_start_delay(is_system_asked ? DELAY_HELD : 0);
}

static void starts_release(bool is_system_asked) {
    run_for(is_system_asked ? 500 : 50);
    if (is_system_asked) {
        platform_test_set_watch_start_delay(0);
        return;
    }
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1)
        platform_test_add_watch_change(watch_id, {}, true);
}

// Ends the application, which has not asked the system when its watches were silent. The starts it leaves behind are answered before the next test counts on
// an idle platform, and before end_test counts file descriptors.
static void app_end_and_settle(bool is_system_asked) {
    CHECK(is_system_asked || platform_test_asked_watch_start_count() == 0);
    app_end();
    platform_test_set_watch_start_delay(0);
    platform_test_silence_watches(false);
    uint64_t start = time_now_nanoseconds();
    while (platform_test_unfinished_watch_start_count() > 0 && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS)
        usleep(1000);
    CHECK(platform_test_unfinished_watch_start_count() == 0);
}

static void test_settings_edited_during_start(bool is_system_asked) {
    String path = path_in(files.directory, "plain.txt");
    CHECK(test_file_write(path, string_literal("text\n")));
    CHECK(file_write_all(settings_path, string_literal("tab_width = 3\n")) == FileResult::Ok);
    starts_begin(is_system_asked);
    app_begin(800, 480, 1.0f, &path, 1);
    CHECK(app.settings_watch_id != INVALID_INDEX && platform_test_is_watch_late(app.settings_watch_id) == is_system_asked);
    CHECK(app.settings.tab_width == 3 && app.theme.is_dark);

    CHECK(file_write_all(settings_path, string_literal("tab_width = 7\ntheme = light\n")) == FileResult::Ok);
    starts_release(is_system_asked);
    CHECK(app.settings.tab_width == 3 && app.theme.is_dark);
    uint64_t start = time_now_nanoseconds();
    while (app.settings.tab_width != 7 && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) run_for(5);
    CHECK(app.settings.tab_width == 7 && !app.theme.is_dark);
    CHECK(file_write_all(settings_path, string_literal("")) == FileResult::Ok);
    app_end_and_settle(is_system_asked);
}

static bool project_lists(uint32_t project_index, const char *relative_path) {
    return project_file_index_find(project_files_index(&app, project_index), string_from_c_string(relative_path)) !=
           INVALID_INDEX;
}

static void test_file_added_during_start(bool is_system_asked) {
    String directory = {};
    const char *name = is_system_asked ? "listed-asked" : "listed-silent";
    git(files.directory, "mkdir -p %s/sub && touch %s/first.txt %s/sub/second.txt", name, name, name);
    CHECK(file_path_resolve(path_in(files.directory, name), &git_arena, &directory) == FileResult::Ok);
    starts_begin(is_system_asked);
    app_begin(800, 480, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_index != INVALID_INDEX);
    CHECK(app.projects[project_index].watch_id != INVALID_INDEX &&
          platform_test_is_watch_late(app.projects[project_index].watch_id) == is_system_asked);
    CHECK(project_lists(project_index, "first.txt") && project_lists(project_index, "sub/second.txt"));
    CHECK(message_is(""));

    git(directory, "touch added.txt sub/added.txt && rm first.txt");
    starts_release(is_system_asked);
    CHECK(project_lists(project_index, "first.txt") && !project_lists(project_index, "added.txt"));
    uint64_t start = time_now_nanoseconds();
    while (!project_lists(project_index, "sub/added.txt") && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS)
        run_for(5);
    CHECK(project_lists(project_index, "added.txt") && project_lists(project_index, "sub/added.txt"));
    CHECK(!project_lists(project_index, "first.txt"));
    app_end_and_settle(is_system_asked);
}

// The git directory lies in the project's directory, where the project's watch covers it, or
// above it, where the git state has watches of its own.
static void test_commit_during_start(bool is_system_asked, bool is_git_directory_in_project) {
    const char *names[] = {"commit-above-silent", "commit-inside-silent", "commit-above-asked", "commit-inside-asked"};
    String top = repository_create(names[(is_system_asked ? 2 : 0) + (is_git_directory_in_project ? 1 : 0)], "");
    git(top, "mkdir sub && printf 'one\\n' > sub/notes.txt");
    commit_all(top, "first");
    String directory = is_git_directory_in_project ? top : path_in(top, "sub");
    starts_begin(is_system_asked);
    app_begin(800, 480, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_index != INVALID_INDEX);
    const ProjectGit *project_git = &app.projects[project_index].git;
    CHECK(base_commit_is(project_index, top, "HEAD"));
    bool has_own_watch = project_git->watch_ids[0] != INVALID_INDEX || project_git->watch_ids[1] != INVALID_INDEX;
    CHECK(has_own_watch == !is_git_directory_in_project);
    CHECK(message_is(""));

    git(top, "printf 'two\\n' >> sub/notes.txt");
    commit_all(top, "second");
    starts_release(is_system_asked);
    CHECK(base_commit_is(project_index, top, "HEAD~1"));
    uint64_t start = time_now_nanoseconds();
    while (!base_commit_is(project_index, top, "HEAD") && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) run_for(5);
    CHECK(base_commit_is(project_index, top, "HEAD") && base_files_are(project_index, top, "HEAD"));
    app_end_and_settle(is_system_asked);
}

static void test_document_rewritten_during_start(bool is_system_asked) {
    String directory = {};
    const char *name = is_system_asked ? "reloaded-asked" : "reloaded-silent";
    git(files.directory, "mkdir -p %s/sub && printf 'as loaded\\n' > %s/sub/notes.txt", name, name);
    CHECK(file_path_resolve(path_in(files.directory, name), &git_arena, &directory) == FileResult::Ok);
    String path = path_in(directory, "sub/notes.txt");
    starts_begin(is_system_asked);
    app_begin(800, 480, 1.0f, &directory, 1);
    open_path(path);
    uint32_t document_index = active_document();
    CHECK(document_index != INVALID_INDEX && active_file_is("notes.txt"));
    const AppDocument *entry = &app.documents[document_index];
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("as loaded\n")));

    CHECK(test_file_write(path, string_literal("rewritten behind the editor\n")));
    starts_release(is_system_asked);
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("as loaded\n")));
    uint64_t start = time_now_nanoseconds();
    while (entry->generation == 0 && time_now_nanoseconds() - start < DEADLINE_NANOSECONDS) run_for(5);
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("rewritten behind the editor\n")));
    CHECK(message_is("reloaded notes.txt: it changed on disk"));
    app_end_and_settle(is_system_asked);
}

// A system that takes ten seconds for every answer costs the start of the application nothing.
static void test_start_cost() {
    String top = repository_create("cost", "");
    git(top, "mkdir sub && printf 'one\\n' > sub/notes.txt");
    commit_all(top, "first");
    // A project whose git directory lies above it has three watches with the one of the settings.
    String directory = path_in(top, "sub");
    constexpr uint32_t ROUND_COUNT = 5;
    uint64_t processor_times[2][ROUND_COUNT];
    uint64_t elapsed_times[2][ROUND_COUNT];
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        for (uint32_t is_delayed = 0; is_delayed < 2; is_delayed += 1) {
            platform_test_set_watch_start_delay(is_delayed != 0 ? 10ull * 1000000000ull : 0);
            uint64_t start = time_now_nanoseconds();
            uint64_t processor_start = test_thread_time_nanoseconds();
            app_begin(800, 480, 1.0f, &directory, 1);
            processor_times[is_delayed][round] = test_thread_time_nanoseconds() - processor_start;
            elapsed_times[is_delayed][round] = time_now_nanoseconds() - start;
            CHECK(project_of(directory) != INVALID_INDEX && base_commit_is(project_of(directory), top, "HEAD"));
            if (is_delayed != 0) CHECK(platform_test_asked_watch_start_count() == 0);
            app_end_and_settle(true);
        }
    }
    uint64_t lowest_processor[2] = {UINT64_MAX, UINT64_MAX};
    uint64_t lowest_elapsed[2] = {UINT64_MAX, UINT64_MAX};
    for (uint32_t round = 0; round < ROUND_COUNT; round += 1) {
        for (uint32_t is_delayed = 0; is_delayed < 2; is_delayed += 1) {
            lowest_processor[is_delayed] = minimum(lowest_processor[is_delayed], processor_times[is_delayed][round]);
            lowest_elapsed[is_delayed] = minimum(lowest_elapsed[is_delayed], elapsed_times[is_delayed][round]);
        }
    }
    printf("measure: creating the application with a project, the lowest of %u: %.1f ms (%.1f ms of processor time of the "
           "thread) "
           "when the system answers a watch at once, %.1f ms (%.1f ms) when it takes ten seconds\n",
           ROUND_COUNT, (double)lowest_elapsed[0] / 1.0e6, (double)lowest_processor[0] / 1.0e6,
           (double)lowest_elapsed[1] / 1.0e6, (double)lowest_processor[1] / 1.0e6);
    CHECK(lowest_processor[1] <= lowest_processor[0] + lowest_processor[0] / 4 + 2000000);
}

int main() {
    project_git_tests_begin();
    should_wait_for_watch_answers = false;
    String settings_directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &settings_directory) == FileResult::Ok);
    // The settings test writes there, so it must be the directory of this test and nothing else.
    if (!string_starts_with(settings_directory, files.user_directory)) {
        fprintf(stderr, "the settings directory is not inside the test directory\n");
        return 1;
    }
    settings_path = join(settings_directory, "settings");

    for (uint32_t is_system_asked = 0; is_system_asked < 2; is_system_asked += 1) {
        test_settings_edited_during_start(is_system_asked != 0);
        end_test("settings_edited_during_start");
        test_file_added_during_start(is_system_asked != 0);
        end_test("file_added_during_start");
        test_commit_during_start(is_system_asked != 0, true);
        end_test("commit_during_start, git directory in the project");
        test_commit_during_start(is_system_asked != 0, false);
        end_test("commit_during_start, git directory above the project");
        test_document_rewritten_during_start(is_system_asked != 0);
        end_test("document_rewritten_during_start");
    }
    test_start_cost();
    end_test("start_cost");

    project_git_tests_end();
    return test_finish("app_watch_start");
}
