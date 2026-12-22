#include <time.h>

#include "platform/platform_test.h"
#include "test_app_project_git_fixture.h"

// What the application shows of a change on disk, by the moment of the change: while a watch has
// not been answered, at its answer, after it, and while the file of a document is still being
// loaded. And what a late answer must leave alone: what the user chose and the settings did not.
// The delay of the tests stands for the busy system.

// A delay that does not end by itself: the test ends it.
constexpr uint64_t DELAY_HELD = 3600ull * 1000000000ull;
// For what only the system can make happen. A wait ends the moment its condition holds.
constexpr uint64_t DEADLINE_NANOSECONDS = 120ull * 1000000000ull;

static String settings_path;

static bool deadline_is_ahead(uint64_t start_nanoseconds) {
    return time_now_nanoseconds() - start_nanoseconds < DEADLINE_NANOSECONDS;
}

// With `is_system_asked` the starts of the watches are held until answers_release. Without it the
// watches are silent, and answers_release makes each report what a late answer makes it report.
static void answers_hold(bool is_system_asked) {
    app_watches_with_system = is_system_asked;
    platform_test_silence_watches(!is_system_asked);
    platform_test_set_watch_start_delay(is_system_asked ? DELAY_HELD : 0);
}

static void answers_release(bool is_system_asked) {
    if (is_system_asked) {
        platform_test_set_watch_start_delay(0);
        return;
    }
    for (uint32_t watch_id = 0; watch_id < PLATFORM_WATCH_LIMIT; watch_id += 1)
        platform_test_add_watch_change(watch_id, {}, true);
}

// Runs the application until every start is answered and what the answers reported is worked off.
static void answers_handle() {
    uint64_t start = time_now_nanoseconds();
    while (platform_test_unfinished_watch_start_count() > 0 && deadline_is_ahead(start)) pump_events(5);
    CHECK(platform_test_unfinished_watch_start_count() == 0);
    pump_events(50);
}

static void app_end_and_settle() {
    app_end();
    platform_test_set_watch_start_delay(0);
    platform_test_silence_watches(false);
    uint64_t start = time_now_nanoseconds();
    while (platform_test_unfinished_watch_start_count() > 0 && deadline_is_ahead(start)) usleep(1000);
    CHECK(platform_test_unfinished_watch_start_count() == 0);
}

static bool session_has_soft_wrap() {
    String text = test_file_bytes(&files, test_user_path(&files, "state/session"));
    return string_find(text, string_literal("\nsoft_wrap = true\n"), 0) != INVALID_OFFSET;
}

// The answer of the settings watch says that the settings directory may have changed. It did not:
// the soft wrap the user toggled, now or in the run before, stays, and the session keeps it.
static void test_late_answer_keeps_soft_wrap(bool is_system_asked) {
    String path = path_in(files.directory, "wrapped.txt");
    CHECK(test_file_write(path, string_literal("text\n")));
    CHECK(file_write_all(settings_path, string_literal("tab_width = 3\n")) == FileResult::Ok);
    answers_hold(is_system_asked);
    app_begin(800, 480, 1.0f, &path, 1);
    CHECK(app.settings_watch_id != INVALID_INDEX && platform_test_is_watch_late(app.settings_watch_id) == is_system_asked);
    CHECK(run("key Option+Command+Z\nwait") && app.settings.should_wrap_lines);
    answers_release(is_system_asked);
    answers_handle();
    CHECK(app.settings.should_wrap_lines && app.settings.tab_width == 3);
    app_end_and_settle();
    CHECK(session_has_soft_wrap());

    answers_hold(is_system_asked);
    app_begin_again(800, 480, 1.0f, &path, 1);
    CHECK(app.settings.should_wrap_lines);
    answers_release(is_system_asked);
    answers_handle();
    CHECK(app.settings.should_wrap_lines);
    app_end_and_settle();
    CHECK(session_has_soft_wrap());

    // Settings that did change take the soft wrap, as they always did.
    answers_hold(is_system_asked);
    app_begin_again(800, 480, 1.0f, &path, 1);
    CHECK(app.settings.should_wrap_lines);
    CHECK(file_write_all(settings_path, string_literal("tab_width = 5\n")) == FileResult::Ok);
    answers_release(is_system_asked);
    uint64_t start = time_now_nanoseconds();
    while (app.settings.tab_width != 5 && deadline_is_ahead(start)) pump_events(5);
    CHECK(app.settings.tab_width == 5 && !app.settings.should_wrap_lines);
    app_end_and_settle();
    CHECK(!session_has_soft_wrap());
    CHECK(file_write_all(settings_path, string_literal("")) == FileResult::Ok);
}

// The file of a document is rewritten when it has been read and the document is not shown yet, and
// in that moment the watch reports it, or the window gets the focus: the document that appears is
// checked against the file.
static void test_change_while_document_loads(bool is_reported_by_watch) {
    String directory = {};
    const char *name = is_reported_by_watch ? "loading-watch" : "loading-focus";
    git(files.directory, "mkdir -p %s/sub && printf 'as loaded\\n' > %s/sub/notes.txt", name, name);
    CHECK(file_path_resolve(path_in(files.directory, name), &git_arena, &directory) == FileResult::Ok);
    String path = path_in(directory, "sub/notes.txt");
    answers_hold(false);
    app_begin(800, 480, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_index != INVALID_INDEX && app.projects[project_index].watch_id != INVALID_INDEX);

    CHECK(app_open_path(&app, path));
    uint64_t start = time_now_nanoseconds();
    while (job_queue_unfinished_count(&app.jobs.queue) > 0 && deadline_is_ahead(start)) usleep(200);
    uint32_t document_index = active_document();
    CHECK(document_index != INVALID_INDEX && !app.documents[document_index].is_loaded);
    CHECK(test_file_write(path, string_literal("rewritten behind the editor\n")));
    if (is_reported_by_watch) {
        platform_test_add_watch_change(app.projects[project_index].watch_id, string_literal("sub"), false);
    } else {
        PlatformEvent focus = {};
        focus.kind = PlatformEventKind::WindowFocus;
        focus.is_focused = true;
        CHECK(platform_test_push_event(&focus));
    }
    pump_events(200);
    const AppDocument *entry = &app.documents[document_index];
    CHECK(entry->is_loaded);
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("rewritten behind the editor\n")));
    app_end_and_settle();
}

// When the change on disk is made, for a watch that is answered late.
enum struct Moment : uint8_t {
    AtAnswer,      // the delay ends and the change is made at once, while the system is asked
    AfterAnswer,   // the answer has been reported and worked off
    Count,
};

static const char *MOMENT_NAMES[(uint32_t)Moment::Count] = {"at-answer", "after-answer"};

static void answers_release_for(Moment moment) {
    answers_release(true);
    if (moment == Moment::AfterAnswer) answers_handle();
}

static const char *moment_name(const char *prefix, Moment moment) {
    static char name[64];
    snprintf(name, sizeof(name), "%s-%s", prefix, MOMENT_NAMES[(uint32_t)moment]);
    return name;
}

static void test_settings_edited(Moment moment) {
    String path = path_in(files.directory, "plain.txt");
    CHECK(test_file_write(path, string_literal("text\n")));
    CHECK(file_write_all(settings_path, string_literal("tab_width = 3\n")) == FileResult::Ok);
    answers_hold(true);
    app_begin(800, 480, 1.0f, &path, 1);
    CHECK(app.settings_watch_id != INVALID_INDEX && platform_test_is_watch_late(app.settings_watch_id));
    CHECK(app.settings.tab_width == 3);
    answers_release_for(moment);
    CHECK(file_write_all(settings_path, string_literal("tab_width = 7\n")) == FileResult::Ok);
    uint64_t start = time_now_nanoseconds();
    while (app.settings.tab_width != 7 && deadline_is_ahead(start)) pump_events(5);
    CHECK(app.settings.tab_width == 7);
    CHECK(file_write_all(settings_path, string_literal("")) == FileResult::Ok);
    app_end_and_settle();
}

static bool project_lists(uint32_t project_index, const char *relative_path) {
    return project_file_index_find(project_files_index(&app, project_index), string_from_c_string(relative_path)) !=
           INVALID_INDEX;
}

static void test_file_added(Moment moment) {
    String directory = {};
    const char *name = moment_name("listed", moment);
    git(files.directory, "mkdir -p %s/sub && touch %s/first.txt", name, name);
    CHECK(file_path_resolve(path_in(files.directory, name), &git_arena, &directory) == FileResult::Ok);
    answers_hold(true);
    app_begin(800, 480, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_index != INVALID_INDEX && platform_test_is_watch_late(app.projects[project_index].watch_id));
    CHECK(project_lists(project_index, "first.txt"));
    answers_release_for(moment);
    CHECK(test_file_write(path_in(directory, "sub/added.txt"), string_literal("x")));
    CHECK(unlink(test_c_string(path_in(directory, "first.txt"))) == 0);
    uint64_t start = time_now_nanoseconds();
    while ((!project_lists(project_index, "sub/added.txt") || project_lists(project_index, "first.txt")) &&
           deadline_is_ahead(start))
        pump_events(5);
    CHECK(project_lists(project_index, "sub/added.txt") && !project_lists(project_index, "first.txt"));
    app_end_and_settle();
}

static void test_commit_made(Moment moment, bool is_git_directory_in_project) {
    String top = repository_create(moment_name(is_git_directory_in_project ? "commit-inside" : "commit-above", moment), "");
    git(top, "mkdir sub && printf 'one\\n' > sub/notes.txt");
    commit_all(top, "first");
    String directory = is_git_directory_in_project ? top : path_in(top, "sub");
    answers_hold(true);
    app_begin(800, 480, 1.0f, &directory, 1);
    uint32_t project_index = project_of(directory);
    CHECK(project_index != INVALID_INDEX && base_commit_is(project_index, top, "HEAD"));
    answers_release_for(moment);
    git(top, "printf 'two\\n' >> sub/notes.txt");
    commit_all(top, "second");
    uint64_t start = time_now_nanoseconds();
    while (!base_commit_is(project_index, top, "HEAD") && deadline_is_ahead(start)) pump_events(5);
    CHECK(base_commit_is(project_index, top, "HEAD") && base_files_are(project_index, top, "HEAD"));
    app_end_and_settle();
}

static void test_document_rewritten(Moment moment) {
    String directory = {};
    const char *name = moment_name("reloaded", moment);
    git(files.directory, "mkdir -p %s/sub && printf 'as loaded\\n' > %s/sub/notes.txt", name, name);
    CHECK(file_path_resolve(path_in(files.directory, name), &git_arena, &directory) == FileResult::Ok);
    String path = path_in(directory, "sub/notes.txt");
    answers_hold(true);
    app_begin(800, 480, 1.0f, &directory, 1);
    open_path(path);
    uint32_t document_index = active_document();
    CHECK(document_index != INVALID_INDEX && active_file_is("notes.txt"));
    const AppDocument *entry = &app.documents[document_index];
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("as loaded\n")));
    answers_release_for(moment);
    CHECK(test_file_write(path, string_literal("rewritten behind the editor\n")));
    uint64_t start = time_now_nanoseconds();
    while (entry->generation == 0 && deadline_is_ahead(start)) pump_events(5);
    CHECK(string_equals(document_bytes(&entry->document, &git_arena), string_literal("rewritten behind the editor\n")));
    app_end_and_settle();
}

int main() {
    project_git_tests_begin();
    should_wait_for_watch_answers = false;
    String settings_directory = {};
    CHECK(user_directory_path(UserDirectory::Settings, &files.arena, &settings_directory) == FileResult::Ok);
    // The settings tests write there, so it must be the directory of this test and nothing else.
    if (!string_starts_with(settings_directory, files.user_directory)) {
        fprintf(stderr, "the settings directory is not inside the test directory\n");
        return 1;
    }
    settings_path = join(settings_directory, "settings");

    test_late_answer_keeps_soft_wrap(false);
    end_test("late_answer_keeps_soft_wrap, silent watches");
    test_late_answer_keeps_soft_wrap(true);
    end_test("late_answer_keeps_soft_wrap, the system asked");
    test_change_while_document_loads(true);
    end_test("change_while_document_loads, reported by the watch");
    test_change_while_document_loads(false);
    end_test("change_while_document_loads, the window gets the focus");

    for (uint32_t index = 0; index < (uint32_t)Moment::Count; index += 1) {
        Moment moment = (Moment)index;
        test_settings_edited(moment);
        end_test(moment_name("settings_edited", moment));
        test_file_added(moment);
        end_test(moment_name("file_added", moment));
        test_commit_made(moment, true);
        end_test(moment_name("commit_made, git directory in the project", moment));
        test_commit_made(moment, false);
        end_test(moment_name("commit_made, git directory above the project", moment));
        test_document_rewritten(moment);
        end_test(moment_name("document_rewritten", moment));
    }

    project_git_tests_end();
    return test_finish("app_watch_start_moments");
}
